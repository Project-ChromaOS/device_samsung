// SPDX-License-Identifier: GPL-2.0-only
// Exercise the real Camera3 worker, submit and flush paths with the hardware
// and allocator replaced by a stalled pipeline. No platform libraries or USB.
#include "hal.cpp"
#include <atomic>
#include <cassert>
#include <chrono>
#include <semaphore>
#include <thread>

struct camera_metadata { int unused; };
namespace {
camera_metadata_t dummy{};
std::binary_semaphore entered(0), resume(0), incoming(0);
std::atomic<bool> stall, shutting;
thread_local bool signalSubmit = false;
std::atomic<unsigned> completed, canceled;
unsigned errorFrame;
native_handle_t buffers[t733::max_requests + 1]{};
void notify(const camera3_callback_ops_t *, const camera3_notify_msg_t *msg)
{
    if (msg->type == CAMERA3_MSG_ERROR) {
        assert(msg->message.error.error_code == CAMERA3_MSG_ERROR_REQUEST);
        errorFrame = msg->message.error.frame_number;
    } else {
        assert(msg->type == CAMERA3_MSG_SHUTTER);
    }
}
void finish(const camera3_callback_ops_t *, const camera3_capture_result_t *r)
{
    assert(r->frame_number == completed.load() + 1);
    assert(r->num_output_buffers == 1);
    auto &out = r->output_buffers[0];
    assert(out.buffer && *out.buffer == &buffers[completed.load() % std::size(buffers)]);
    assert(out.acquire_fence == -1);
    if (!r->result) {
        assert(errorFrame == r->frame_number && !r->partial_result);
        assert(out.status == CAMERA3_BUFFER_STATUS_ERROR);
        assert(out.release_fence == int(r->frame_number));
        ++canceled;
    } else {
        assert(out.status == CAMERA3_BUFFER_STATUS_OK && out.release_fence == -1);
    }
    ++completed;
}
const camera3_callback_ops_t callbacks{finish, notify};
} // namespace

extern "C" void free_camera_metadata(camera_metadata_t *) {}
namespace t733 {
int64_t monotonic_ns()
{
    // submit() records the timestamp before attempting to take the lock.
    if (signalSubmit) {
        signalSubmit = false;
        incoming.release();
    }
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
int Capture::detect(bool *focus) { *focus = false; return 1; }
int Capture::start(unsigned id, bool, Readout type, CaptureState, bool continuous_full)
{
    sensor_id = id;
    buffer_count = continuous_full ? max_raw_buffers : min_raw_buffers;
    mode = readout(id, type);
    return 0;
}
int Capture::switchMode(Readout type) { mode = readout(sensor_id, type); return 0; }
void Capture::stop()
{
    if (shutting.exchange(false)) {
        entered.release();
        resume.acquire();
    }
    sensor_id = -1;
}
CaptureState Capture::state() const { return {}; }
int Capture::read(RawFrame *frame) { frame->timestamp = monotonic_ns(); return 0; }
int Capture::release(const RawFrame &) { return 0; }
int Capture::setExposure(int, int) { return 0; }
int Capture::setFocus(int) { return -ENODEV; }
void Isp::reset(unsigned) {}
void Isp::clear() {}
bool Isp::prepare(Mode, size_t) { return true; }
Params Isp::measure(const RawFrame &, int, int, int, bool, Region, Antibanding, bool) { return {}; }
int Isp::iso(unsigned, int, float) { return 100; }
bool Isp::render(const RawFrame &) { return true; }
Settings parse(const camera_metadata_t *, unsigned, bool) { return {}; }
bool supported(unsigned, int, unsigned, unsigned) { return true; }
camera_metadata_t *metadata(int, Settings, const Result *) { return &dummy; }
camera_metadata_t *characteristics(int, bool) { return &dummy; }
bool fill(Isp &, camera3_stream_buffer_t &out, Settings, Shot, int *)
{
    if (stall.exchange(false)) {
        entered.release();
        resume.acquire();
    }
    out.acquire_fence = out.release_fence = -1;
    return true;
}
} // namespace t733

static void checkPreviewTiming()
{
    using namespace t733;
    constexpr int64_t stamp = 2000000000;
    constexpr int64_t submit = stamp + 2 * frame_ns;
    RawFrame raw{};
    raw.sequence = 18;
    raw.timestamp = stamp;
    PreviewTiming prev{submit - 1, 17};
    assert(prev.accept(raw, submit));
    assert(!PreviewTiming{}.accept(raw, submit));
    assert(PreviewTiming{}.accept(raw, submit - 1));
    assert(!prev.accept(raw, submit + frame_ns / 4));
    assert(!prev.accept(raw, submit + 240000000));
    prev.ready = submit + 1;
    assert(!prev.accept(raw, submit));
    prev.ready = submit;
    assert(prev.accept(raw, submit + frame_ns / 4 - 1));
    assert(!prev.accept(raw, submit + frame_ns / 4));
    prev.sequence = 16;
    assert(!prev.accept(raw, submit));
    raw.sequence = 0;
    prev.sequence = UINT32_MAX;
    assert(prev.accept(raw, submit));
    prev.ready = submit + frame_ns - 1;
    assert(prev.accept(raw, prev.ready));
    assert(!prev.accept(raw, prev.ready + 1));
    for (unsigned id : {0u, 1u}) {
        for (Readout type : {Readout::full, Readout::binned}) {
            const auto m = readout(id, type);
            const auto period = int64_t(m.line_ns) * m.frame_lines;
            raw.sequence = 1;
            raw.timestamp = stamp + period;
            for (int ms = 0; ms <= 300; ++ms) {
                const int64_t now = stamp + ms * 1000000LL;
                const bool normal = now - raw.timestamp < 2 * frame_ns;
                const bool next = now - raw.timestamp < 3 * frame_ns;
                for (int wait : {-1, 0, 1, 8, 9, 20, 33, 66, 240}) {
                    prev = {now - wait * 1000000LL, 0};
                    const bool immediate = wait >= 0 && wait <= 8;
                    assert(prev.accept(raw, now) == (immediate ? next : normal));
                    ++prev.sequence;
                    assert(prev.accept(raw, now) == normal);
                }
            }
        }
    }
    puts("PASS bounded preview handoff, queue, pause, sequence and restart cases");
}

int main()
{
    checkPreviewTiming();
    using namespace t733;
    setvbuf(stdout, nullptr, _IOLBF, 0);
    alarm(30);
    auto &module = HAL_MODULE_INFO_SYM;
    assert(!module.init());
    hw_device_t *hw = nullptr;
    assert(!module.common.methods->open(&module.common, "0", &hw));
    auto *camera = reinterpret_cast<camera3_device_t *>(hw);
    auto *ops = camera->ops;
    assert(!ops->initialize(camera, &callbacks));
    camera3_stream_t a{}, b{};
    a.width = b.width = width;
    a.height = b.height = height;
    a.format = b.format = yuv_format;
    camera3_stream_t *streams[] = {&a, &b};
    camera3_stream_configuration_t config{};
    config.num_streams = 2;
    config.streams = streams;
    assert(!ops->configure_streams(camera, &config));
    unsigned sent = 0, escaped = 0, missed = 0;
    auto send = [&](int which) {
        buffer_handle_t handle = &buffers[sent % std::size(buffers)];
        camera3_stream_buffer_t buf{streams[which], &handle, CAMERA3_BUFFER_STATUS_OK,
                                    int(sent + 1), -1};
        camera3_capture_request_t req{};
        req.frame_number = ++sent;
        req.settings = &dummy;
        req.num_output_buffers = 1;
        req.output_buffers = &buf;
        assert(!ops->process_capture_request(camera, &req));
    };
    constexpr int trials = 1000;
    for (int i = 0; i < trials; ++i) {
        unsigned before = canceled.load();
        stall = true;
        send(0);
        entered.acquire();
        for (unsigned n = 1; n < max_requests; ++n) send(0);
        unsigned flushed = 0;
        auto flush = [&] {
            assert(!ops->flush(camera));
            flushed = completed.load();
        };
        // The fifth buffer is on an independent stream. It is allowed
        // despite the first stream having max_buffers outstanding.
        auto late = [&] {
            signalSubmit = true;
            send(1);
        };
        std::thread submitter;
        if (!(i % 2)) {
            // Enter submit before flush. The first stream is already full.
            submitter = std::thread(late);
            incoming.acquire();
        }
        std::thread flush_thread(flush);
        for (;;) {
            {
                Lock guard(&dev.mutex);
                if (dev.flushing) break;
            }
            std::this_thread::yield();
        }
        if (i % 2) {
            // Arrive after flush has begun, but before it can return.
            submitter = std::thread(late);
            incoming.acquire();
        }
        // A late request should not wait for the current frame to finish.
        submitter.join();
        resume.release();
        flush_thread.join();
        if (flushed != sent) ++escaped;
        while (completed.load() != sent) std::this_thread::yield();
        if (canceled.load() - before != max_requests) ++missed;
    }
    // Stop can block inside a V4L2 ioctl while holding the device mutex.
    // Reproduce an arrival at exactly that point, after the queue is empty.
    for (int i = 0; i < trials; ++i) {
        unsigned before = canceled.load(), flushed = 0;
        send(0);
        while (completed.load() != sent) std::this_thread::yield();
        shutting = true;
        std::thread flush_thread([&] {
            assert(!ops->flush(camera));
            flushed = completed.load();
        });
        entered.acquire();
        std::thread submitter([&] {
            signalSubmit = true;
            send(1);
        });
        incoming.acquire();
        resume.release();
        submitter.join();
        flush_thread.join();
        if (flushed != sent) ++escaped;
        while (completed.load() != sent) std::this_thread::yield();
        if (canceled.load() != before + 1) ++missed;
    }
    assert(!hw->close(hw));
    printf("flush overlap trials=%d returned_early=%u uncanceled=%u completed=%u\n",
           2 * trials, escaped, missed, completed.load());
    assert(!escaped && !missed);
    puts("PASS concurrent Camera3 submission during flush and returned fences");
}
