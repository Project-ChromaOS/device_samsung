// SPDX-License-Identifier: GPL-2.0-only
// Camera3 request ownership, cancellation and error recovery with sensor bars.
#include "metadata.h"
#include <cros-camera/camera_buffer_manager.h>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

using namespace t733;
using Manager = cros::CameraBufferManager;
namespace {
#define CHECK(x) do { if (!(x)) { printf("queue failure %d: %s\n", __LINE__, #x); return 1; } } while (0)
#define EXPECT(x) do { if (!(x)) { printf("callback failure %d: %s\n", __LINE__, #x); ++errors; } } while (0)

constexpr unsigned slots = max_requests;
pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
unsigned errors, completed, canceled, returned, bufferErrors, shutters;
uint64_t shutter, previous;
// Collect only the regular bursts. Print after all callbacks so that logs
// cannot delay the next submission within a burst.
constexpr unsigned burstLimit = 256;
struct Timing {
    uint64_t submitted, shutter, delivered;
};
Timing burst[burstLimit];
unsigned burstFirst;
unsigned slowFrame, holdRaw;
uint64_t slowTimes[slots];
constexpr unsigned pressureFrames = 12;
unsigned pressureFirst, pressureFailures;
uint64_t pressureTimes[pressureFrames], stallAge;

uint64_t now()
{
    timespec t{};
    if (clock_gettime(CLOCK_MONOTONIC, &t)) _exit(1);
    return uint64_t(t.tv_sec) * 1000000000 + t.tv_nsec;
}
int blocked = -1;
buffer_handle_t handles[slots]{};
enum class Phase { regular, timeout, interrupt };
Phase phase;
struct Overlap {
    camera3_device_t *cam;
    buffer_handle_t handle;
    unsigned first, finish;
    int fence, status;
    bool paused, started, release;
    uint64_t time;
} overlap{};

void note(const camera3_callback_ops_t *, const camera3_notify_msg_t *msg)
{
    pthread_mutex_lock(&mutex);
    if (msg->type == CAMERA3_MSG_SHUTTER) {
        shutter = msg->message.shutter.timestamp;
        EXPECT(msg->message.shutter.frame_number == completed+1 && shutter > previous);
        previous = shutter;
        ++shutters;
        // Hold the RAW buffer *before* demosaicing while the kernel and
        // sensor keep streaming. Never alter reported sensor timestamps.
        // Delay the worker before demosaicing. The synchronous submitter
        // does not yet own its output buffer and cannot queue the next shot.
        if (holdRaw && msg->message.shutter.frame_number == holdRaw) {
            const uint64_t until = shutter + 91000000;
            const auto t = now();
            if (t < until) usleep((until - t + 999) / 1000);
        }
        if (pressureFirst) {
            unsigned index = msg->message.shutter.frame_number - pressureFirst;
            EXPECT(index < pressureFrames);
            if (index < pressureFrames) pressureTimes[index] = shutter;
            if (!index) {
                const uint64_t until = shutter + 120000000;
                auto start = now();
                if (start < until) usleep((until - start + 999) / 1000);
                stallAge = now() - shutter;
            }
        }
    } else {
        EXPECT(msg->type == CAMERA3_MSG_ERROR);
        EXPECT(msg->message.error.frame_number == completed+1);
        if (msg->message.error.error_code == CAMERA3_MSG_ERROR_BUFFER) {
            EXPECT(phase == Phase::timeout);
            ++bufferErrors;
        } else {
            EXPECT(phase == Phase::interrupt);
            EXPECT(msg->message.error.error_code == CAMERA3_MSG_ERROR_REQUEST);
            ++canceled;
        }
    }
    pthread_mutex_unlock(&mutex);
}

void finish(const camera3_callback_ops_t *, const camera3_capture_result_t *r)
{
    pthread_mutex_lock(&mutex);
    EXPECT(r->frame_number == completed+1);
    EXPECT(r->num_output_buffers == 1 && r->output_buffers);
    if (r->output_buffers) {
        const auto &out = *r->output_buffers;
        bool late = overlap.first && r->frame_number == overlap.first + slots;
        EXPECT(out.buffer && *out.buffer == (late ? overlap.handle : handles[completed%slots]));
        if (late) {
            EXPECT(out.status == CAMERA3_BUFFER_STATUS_ERROR && !r->result);
            EXPECT(out.release_fence == overlap.fence);
        }
        EXPECT(out.acquire_fence == -1);
        if (out.status == CAMERA3_BUFFER_STATUS_ERROR) {
            EXPECT(phase != Phase::regular);
            ++returned;
            if (phase == Phase::timeout) EXPECT(out.release_fence == blocked);
            if (out.release_fence >= 0) EXPECT(!close(out.release_fence));
        } else {
            EXPECT(phase != Phase::timeout && out.release_fence == -1);
        }
    }
    if (r->result) {
        camera_metadata_ro_entry_t e{};
        EXPECT(r->partial_result == 1);
        EXPECT(!find_camera_metadata_ro_entry(r->result, ANDROID_SENSOR_TIMESTAMP, &e) &&
               e.count == 1 && uint64_t(e.data.i64[0]) == shutter);
        EXPECT(!find_camera_metadata_ro_entry(r->result, ANDROID_SENSOR_TEST_PATTERN_MODE, &e) &&
               e.count == 1 && e.data.i32[0] == ANDROID_SENSOR_TEST_PATTERN_MODE_COLOR_BARS);
    } else {
        EXPECT(phase == Phase::interrupt && r->partial_result == 0);
    }
    // Model a slow first consumer without moving the sensor timestamps.
    // The next three requests were already queued before this callback.
    if (slowFrame && r->frame_number >= slowFrame && r->frame_number - slowFrame < slots) {
        slowTimes[r->frame_number - slowFrame] = shutter;
        if (r->frame_number == slowFrame) {
            const uint64_t until = shutter + 108000000;
            uint64_t start = now();
            if (start < until) usleep((until - start + 999) / 1000);
            EXPECT(now() >= until);
        }
    }
    if (overlap.first && r->frame_number == overlap.first) {
        EXPECT(r->result && r->output_buffers[0].status == CAMERA3_BUFFER_STATUS_OK);
        overlap.paused = true;
        pthread_cond_broadcast(&changed);
        timespec limit;
        clock_gettime(CLOCK_REALTIME, &limit);
        ++limit.tv_sec;
        int rc = 0;
        while (!rc && !overlap.release) rc = pthread_cond_timedwait(&changed, &mutex, &limit);
        EXPECT(!rc && overlap.release);
    }
    if (burstFirst) {
        unsigned index = r->frame_number - burstFirst;
        EXPECT(index < burstLimit && r->result);
        if (index < burstLimit) {
            burst[index].shutter = shutter;
            burst[index].delivered = now();
        }
    }
    ++completed;
    pthread_cond_broadcast(&changed);
    pthread_mutex_unlock(&mutex);
}

const camera3_callback_ops_t callbacks{finish, note};

bool waitFor(unsigned frame)
{
    timespec deadline{};
    clock_gettime(CLOCK_REALTIME,&deadline);
    deadline.tv_sec += 3;
    pthread_mutex_lock(&mutex);
    int rc = 0;
    while (!rc && completed < frame && !errors)
        rc = pthread_cond_timedwait(&changed,&mutex,&deadline);
    bool ok = !rc && !errors && completed >= frame;
    pthread_mutex_unlock(&mutex);
    return ok;
}

int run(camera_module_t *module, unsigned id, bool video)
{
    hw_device_t *hw = nullptr;
    CHECK(!module->common.methods->open(&module->common,id ? "1" : "0",&hw));
    auto *cam = reinterpret_cast<camera3_device_t *>(hw);
    auto *ops = cam->ops;
    CHECK(!ops->initialize(cam,&callbacks));
    camera3_stream_t stream{};
    camera3_stream_t *list[] = {&stream,&stream};
    stream.width = video ? 1920 : 1280;
    stream.height = video ? 1080 : 720;
    stream.format = yuv_format;
    stream.usage = GRALLOC_USAGE_HW_VIDEO_ENCODER | GRALLOC_USAGE_HW_COMPOSER;
    camera3_stream_configuration_t cfg{};
    cfg.streams = list;
    cfg.num_streams = 2;
    CHECK(ops->configure_streams(cam,&cfg) == -EINVAL);
    cfg.num_streams = 1;
    stream.width = 1279;
    CHECK(ops->configure_streams(cam,&cfg) == -EINVAL);
    stream.width = video ? 1920 : 1280;
    CHECK(!ops->configure_streams(cam,&cfg));
    CHECK(stream.max_buffers == slots);
    auto *mgr = Manager::GetInstance();
    CHECK(mgr);
    for (auto &h : handles) {
        uint32_t pitch = 0;
        CHECK(!mgr->Allocate(stream.width,stream.height,stream.format,stream.usage,&h,&pitch));
    }
    const auto *tpl = ops->construct_default_request_settings(cam,CAMERA3_TEMPLATE_VIDEO_RECORD);
    CHECK(tpl);
    auto *settings = clone_camera_metadata(tpl);
    CHECK(settings);
    camera_metadata_entry_t e{};
    int32_t pattern = ANDROID_SENSOR_TEST_PATTERN_MODE_COLOR_BARS;
    CHECK(!find_camera_metadata_entry(settings,ANDROID_SENSOR_TEST_PATTERN_MODE,&e));
    CHECK(!update_camera_metadata_entry(settings,e.index,&pattern,1,nullptr));
    uint8_t off = ANDROID_CONTROL_AF_MODE_OFF;
    CHECK(!find_camera_metadata_entry(settings,ANDROID_CONTROL_AF_MODE,&e));
    CHECK(!update_camera_metadata_entry(settings,e.index,&off,1,nullptr));

    unsigned sent = completed;
    auto submit = [&](const camera_metadata_t *controls, int fence,
                      camera3_stream_t *extra = nullptr) {
        buffer_handle_t local = extra ? overlap.handle : handles[sent%slots];
        camera3_stream_buffer_t buf{extra ? extra : &stream,&local,CAMERA3_BUFFER_STATUS_OK,fence,-1};
        camera3_capture_request_t req{};
        req.frame_number = sent+1;
        req.settings = controls;
        req.output_buffers = &buf;
        req.num_output_buffers = 1;
        int ret = ops->process_capture_request(cam,&req);
        if (!ret) ++sent;
        // The framework is free to reuse the request storage right away.
        local = nullptr;
        buf = {};
        return ret;
    };

    phase = Phase::regular;
    CHECK(submit(nullptr,-1) == -EINVAL);
    CHECK(submit(settings,-2) == -EINVAL);
    for (int pass = 0; pass < 2; ++pass) {
        unsigned begin = sent;
        uint64_t first = 0;
        burstFirst = begin + 1;
        for (unsigned n = 0; n < (video ? burstLimit : 128); ++n) {
            if (n >= slots) CHECK(waitFor(sent - slots + 1));
            int fd = n % 7 ? -1 : eventfd(1,EFD_CLOEXEC|EFD_NONBLOCK);
            CHECK(n%7 || fd >= 0);
            burst[n].submitted = now();
            CHECK(!submit(n == 0 ? settings : nullptr,fd));
            if (n == 0) {
                CHECK(waitFor(sent));
                first = previous;
            }
        }
        CHECK(waitFor(sent));
        double rate = (sent - begin - 1) * 1.e9 / (previous-first);
        printf("queue id=%u pass=%d depth=%u frames=%u fps=%.3f\n",id,pass,slots,sent-begin,rate);
        CHECK(rate > 25 && rate < 31);
        burstFirst = 0;
        const auto origin = burst[0].submitted;
        CHECK(first == burst[0].shutter && previous == burst[sent - begin - 1].shutter);
        // Nanoseconds since the first submission. Frame 1 waits for frame 0
        // to return, then up to four requests are kept in flight.
        for (unsigned n = 0; n < sent - begin; ++n) {
            const auto &t = burst[n];
            CHECK(t.submitted >= origin && t.shutter >= origin &&
                  t.delivered >= t.shutter && t.delivered >= t.submitted);
            if (n % 16 == 0) printf("cadence id=%u pass=%d start=%u", id, pass, n);
            printf(" %llu/%llu/%llu", static_cast<unsigned long long>(t.submitted - origin),
                   static_cast<unsigned long long>(t.shutter - origin),
                   static_cast<unsigned long long>(t.delivered - origin));
            if (n % 16 == 15) putchar('\n');
        }
        if (!pass) usleep(900000); // idle timeout, transparently reopen on demand
    }

    if (video) {
        for (unsigned pass = 0; pass < 3; ++pass) {
            pressureFirst = sent + 1;
            stallAge = 0;
            for (unsigned i = 0; i < pressureFrames; ++i) {
                if (i >= slots) CHECK(waitFor(sent - slots + 1));
                CHECK(!submit(nullptr, -1));
            }
            CHECK(waitFor(sent));
            pressureFirst = 0;
            uint64_t longest = 0;
            for (unsigned i = 1; i < pressureFrames; ++i) {
                uint64_t delta = pressureTimes[i] - pressureTimes[i-1];
                if (delta > longest) longest = delta;
            }
            printf("pressure id=%u pass=%u frames=%u stall_ms=%.2f longest_ms=%.2f\n",
                   id, pass, pressureFrames, stallAge / 1.e6, longest / 1.e6);
            // Finish both camera sessions before reporting timing failures.
            // This also closes the stream normally in the four-buffer control.
            if (stallAge < 120000000 || longest < 25000000 || longest > 50000000)
                ++pressureFailures;
        }
    }

    if (video) {
        // Compare equally late second submissions after a slow first
        // result and after an actual client pause. Let each burst drain.
        for (unsigned pass = 0; pass < 6; ++pass) {
            const bool pause = pass & 1;
            burstFirst = sent + 1;
            if (!pause) holdRaw = burstFirst;
            for (unsigned i = 0; i < pressureFrames; ++i) {
                if (i == 1 && pause) {
                    const auto until = burst[0].shutter + 111000000;
                    const auto t = now();
                    if (t < until) usleep((until - t + 999) / 1000);
                }
                burst[i].submitted = now();
                CHECK(!submit(nullptr, -1) && waitFor(sent));
            }
            holdRaw = burstFirst = 0;
            const auto zero = burst[0].submitted;
            printf("handoff id=%u pass=%u pause=%u", id, pass, unsigned(pause));
            for (unsigned i = 0; i < pressureFrames; ++i) {
                const auto &t = burst[i];
                printf(" %lld/%lld/%lld", static_cast<long long>(t.submitted)-static_cast<long long>(zero),
                       static_cast<long long>(t.shutter)-static_cast<long long>(zero),
                       static_cast<long long>(t.delivered)-static_cast<long long>(zero));
            }
            putchar('\n');
        }
    }

    // A delayed callback is not a client pause. Preserve all queued
    // frames, then discard old frames when submissions actually stop.
    slowFrame = sent + 1;
    for (unsigned i = 0; i < slots; ++i) CHECK(!submit(nullptr,-1));
    CHECK(waitFor(sent));
    slowFrame = 0;
    uint64_t longest = 0;
    for (unsigned i = 1; i < slots; ++i) {
        uint64_t interval = slowTimes[i] - slowTimes[i-1];
        if (interval > longest) longest = interval;
    }
    usleep(240000);
    uint64_t resume = now();
    CHECK(!submit(nullptr,-1) && waitFor(sent));
    uint64_t age = previous < resume ? resume - previous : 0;
    printf("backlog id=%u longest_ms=%.2f resume_age_ms=%.2f\n", id, longest / 1.e6, age / 1.e6);
    CHECK(longest >= 25000000 && longest <= 50000000);
    CHECK(age < 2 * frame_ns);
    printf("PASS queue id=%u slow consumer and fresh resume\n", id);

    phase = Phase::timeout;
    blocked = eventfd(0,EFD_NONBLOCK|EFD_CLOEXEC);
    CHECK(blocked >= 0 && !submit(nullptr,blocked));
    CHECK(waitFor(sent) && bufferErrors == id+1);
    CHECK(!ops->flush(cam));
    phase = Phase::interrupt;
    unsigned before = canceled;
    for (unsigned i = 0; i < slots; ++i) CHECK(!submit(i ? nullptr : settings,-1));
    CHECK(!ops->flush(cam));
    CHECK(waitFor(sent) && canceled > before && returned == canceled + bufferErrors);
    phase = Phase::regular;
    CHECK(!submit(settings,-1) && waitFor(sent));
    CHECK(!ops->flush(cam));
    CHECK(shutters + canceled == sent);
    const unsigned basicCanceled = canceled - before;

    // Preserve a spare buffer on a second stream while the primary stream
    // occupies the entire capture pipeline. Hold the first callback until
    // the late fifth request is admitted concurrently with flush().
    camera3_stream_t extra{};
    extra.width = 640;
    extra.height = 360;
    extra.format = yuv_format;
    extra.usage = GRALLOC_USAGE_HW_COMPOSER;
    list[1] = &extra;
    cfg.num_streams = 2;
    CHECK(!ops->configure_streams(cam, &cfg));
    uint32_t stride = 0;
    overlap = {};
    CHECK(!mgr->Allocate(extra.width, extra.height, extra.format, extra.usage,
                         &overlap.handle, &stride));
    overlap.fence = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    CHECK(overlap.fence >= 0);
    overlap.cam = cam;
    overlap.first = sent + 1;
    before = canceled;
    phase = Phase::interrupt;
    for (unsigned n = 0; n < slots; ++n) CHECK(!submit(n ? nullptr : settings, -1));
    auto waitFlag = [](const bool &flag) {
        timespec limit;
        clock_gettime(CLOCK_REALTIME, &limit);
        limit.tv_sec += 3;
        pthread_mutex_lock(&mutex);
        int ret = 0;
        while (!ret && !flag) ret = pthread_cond_timedwait(&changed, &mutex, &limit);
        pthread_mutex_unlock(&mutex);
        return ret == 0;
    };
    CHECK(waitFlag(overlap.paused));
    pthread_t worker{};
    CHECK(!pthread_create(&worker, nullptr, [](void *) -> void * {
        pthread_mutex_lock(&mutex);
        overlap.started = true;
        pthread_cond_broadcast(&changed);
        pthread_mutex_unlock(&mutex);
        uint64_t begin = now();
        int rc = overlap.cam->ops->flush(overlap.cam);
        pthread_mutex_lock(&mutex);
        overlap.time = now() - begin;
        overlap.finish = completed;
        overlap.status = rc;
        pthread_mutex_unlock(&mutex);
        return nullptr;
    }, nullptr));
    CHECK(waitFlag(overlap.started));
    uint64_t begin = now();
    int rc = submit(nullptr, overlap.fence, &extra);
    uint64_t submitTime = now() - begin;
    pthread_mutex_lock(&mutex);
    bool held = completed == overlap.first - 1 && !overlap.finish;
    overlap.release = true;
    pthread_cond_broadcast(&changed);
    pthread_mutex_unlock(&mutex);
    CHECK(!pthread_join(worker, nullptr));
    CHECK(!rc && !overlap.status && held && overlap.finish == sent && waitFor(sent));
    CHECK(submitTime < 500000000 && overlap.time <= 1000000000);
    CHECK(canceled == before + slots && returned == canceled + bufferErrors);
    CHECK(shutters + canceled == sent);
    printf("PASS flush overlap id=%u submitted_us=%llu flush_us=%llu canceled=%u fence=returned\n",
           id, static_cast<unsigned long long>(submitTime / 1000),
           static_cast<unsigned long long>(overlap.time / 1000), canceled - before);
    CHECK(!mgr->Free(overlap.handle));
    overlap = {};
    phase = Phase::regular;
    CHECK(!submit(settings, -1) && waitFor(sent));
    CHECK(!ops->flush(cam) && shutters + canceled == sent);
    CHECK(!hw->close(hw));
    free_camera_metadata(settings);
    for (auto &h : handles) {
        CHECK(!mgr->Free(h));
        h = nullptr;
    }
    printf("PASS queue id=%u idle resume, fence timeout, flush canceled=%u and recovery\n",
           id,basicCanceled);
    return 0;
}
} // namespace

int main(int argc, char **argv)
{
    setvbuf(stdout,nullptr,_IOLBF,0);
    bool video = argc == 3 && !strcmp(argv[2],"--video");
    CHECK(argc == 2 || video);
    void *lib = dlopen(argv[1],RTLD_NOW|RTLD_LOCAL);
    CHECK(lib);
    auto *module = static_cast<camera_module_t *>(dlsym(lib,"HMI"));
    CHECK(module && !module->init() && module->get_number_of_cameras() == 2);
    CHECK(!run(module,0,video));
    CHECK(!run(module,1,video));
    CHECK(!errors);
    if (video) printf("pressure failures=%u\n", pressureFailures);
    CHECK(!pressureFailures);
    puts("PASS four outstanding requests, copied handles, fence ownership and cancellation");
    return 0;
}
