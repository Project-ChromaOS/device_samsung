// SPDX-License-Identifier: GPL-2.0-only
// Camera3 sensor colour bars -> independent DMA-BUFs -> Venus or OpenH264 in RAM.
// No user session, file output, microphone input or camera service tokens.
#include "metadata.h"
#include "imported-buffer.h"
#include "camera-sandbox.h"
#include <wels/codec_api.h>
#include <cros-camera/cros_camera_hal.h>
#include <algorithm>
#include <cstdio>
#include <dlfcn.h>
#include <pthread.h>
#include <sys/stat.h>
#include <time.h>

using namespace t733;
using Manager = cros::CameraBufferManager;
#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "record failure %d: %s\n", __LINE__, #x); _exit(1); } } while (0)
#include "venus-record.h"
#include <optional>
#include "record-duration.h"
namespace {
constexpr unsigned count = recording::frames;
constexpr unsigned max_streams = 2;
// The HAL owns at most max_requests. As with a real video client the
// downstream consumer has a separate bounded pool of completed buffers.
constexpr unsigned slots = max_requests + 4;
uint64_t now()
{
    timespec ts{};
    CHECK(!clock_gettime(CLOCK_MONOTONIC, &ts));
    return ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}
struct Timing {
    uint64_t submitted, sensor, notify, done, start, encoded;
};
struct Slot {
    buffer_handle_t memory[max_streams]{};
    ImportedBuffer imported[max_streams];
};
struct Session {
    Slot buffers[slots];
    Timing frames[count]{};
    uint64_t shutter = 0;
    unsigned completed = 0;
    unsigned consumed = 0;
    unsigned id = 0;
    unsigned outputs = 2;
};
Session *active;
pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t changed = PTHREAD_COND_INITIALIZER;

void note(const camera3_callback_ops_t *, const camera3_notify_msg_t *msg)
{
    pthread_mutex_lock(&mutex);
    CHECK(msg->type == CAMERA3_MSG_SHUTTER);
    CHECK(msg->message.shutter.frame_number == active->completed + 1);
    CHECK(msg->message.shutter.timestamp > active->shutter);
    active->shutter = msg->message.shutter.timestamp;
    CHECK(active->completed < count);
    auto &frame = active->frames[active->completed];
    frame.sensor = active->shutter;
    frame.notify = now();
    pthread_mutex_unlock(&mutex);
}

void finish(const camera3_callback_ops_t *, const camera3_capture_result_t *r)
{
    pthread_mutex_lock(&mutex);
    CHECK(r->frame_number == active->completed + 1);
    CHECK(r->result && r->partial_result == 1 && r->num_output_buffers == active->outputs);
    auto &slot = active->buffers[active->completed % slots];
    for (unsigned i = 0; i < active->outputs; ++i) {
        const auto &buf = r->output_buffers[i];
        CHECK(buf.buffer && *buf.buffer == slot.imported[i].handle);
        CHECK(buf.status == CAMERA3_BUFFER_STATUS_OK);
        CHECK(buf.acquire_fence == -1 && buf.release_fence == -1);
    }
    camera_metadata_ro_entry_t e{};
    CHECK(!find_camera_metadata_ro_entry(r->result, ANDROID_SENSOR_TIMESTAMP, &e));
    CHECK(e.count == 1 && uint64_t(e.data.i64[0]) == active->shutter);
    CHECK(!find_camera_metadata_ro_entry(r->result, ANDROID_CONTROL_AF_MODE, &e));
    CHECK(e.count == 1 && e.data.u8[0] == (active->id ? ANDROID_CONTROL_AF_MODE_OFF :
                                                       ANDROID_CONTROL_AF_MODE_CONTINUOUS_VIDEO));
    CHECK(!find_camera_metadata_ro_entry(r->result, ANDROID_SENSOR_TEST_PATTERN_MODE, &e));
    CHECK(e.count == 1 && e.data.i32[0] == ANDROID_SENSOR_TEST_PATTERN_MODE_COLOR_BARS);
    active->frames[active->completed].done = now();
    ++active->completed;
    pthread_cond_broadcast(&changed);
    pthread_mutex_unlock(&mutex);
}

const camera3_callback_ops_t callbacks{finish, note};

// Plane sizes in the camera API describe visible rows. A single-planar
// NV12 encoder instead needs the UV offset and the full DMA-BUF extent.
void describe(buffer_handle_t handle)
{
    CHECK(Manager::GetDrmPixelFormat(handle) == V4L2_PIX_FMT_NV12);
    CHECK(Manager::GetNumPlanes(handle) == 2);
    struct stat st[2]{};
    for (unsigned i = 0; i < 2; ++i) {
        int fd = Manager::GetPlaneFd(handle, i);
        CHECK(fd >= 0 && !fstat(fd, &st[i]));
        off_t offset = Manager::GetPlaneOffset(handle, i);
        CHECK(offset >= 0 && st[i].st_size > offset);
        CHECK(Manager::GetPlaneSize(handle, i) <= size_t(st[i].st_size - offset));
    }
    printf("NV12 %ux%u planes=2 modifier=%llx stride=%zu,%zu size=%zu,%zu "
           "offset=%lld,%lld allocation=%lld,%lld shared=%u\n",
           Manager::GetWidth(handle), Manager::GetHeight(handle),
           (unsigned long long)Manager::GetModifier(handle),
           Manager::GetPlaneStride(handle, 0), Manager::GetPlaneStride(handle, 1),
           Manager::GetPlaneSize(handle, 0), Manager::GetPlaneSize(handle, 1),
           (long long)Manager::GetPlaneOffset(handle, 0),
           (long long)Manager::GetPlaneOffset(handle, 1),
           (long long)st[0].st_size, (long long)st[1].st_size,
           unsigned(st[0].st_dev == st[1].st_dev && st[0].st_ino == st[1].st_ino));
}

ISVCEncoder *encoder()
{
    ISVCEncoder *enc = nullptr;
    CHECK(!WelsCreateSVCEncoder(&enc) && enc);
    SEncParamExt cfg{};
    CHECK(!enc->GetDefaultParams(&cfg));
    cfg.iUsageType = CAMERA_VIDEO_REAL_TIME;
    cfg.iComplexityMode = MEDIUM_COMPLEXITY;
    cfg.bEnableFrameSkip = false;
    cfg.bEnableDenoise = false;
    cfg.eSpsPpsIdStrategy = SPS_LISTING;
    cfg.iSpatialLayerNum = cfg.iTemporalLayerNum = 1;
    cfg.uiIntraPeriod = fps;
    cfg.iRCMode = RC_BITRATE_MODE;
    auto &layer = cfg.sSpatialLayers[0];
    layer.uiProfileIdc = PRO_BASELINE;
    layer.fFrameRate = cfg.fMaxFrameRate = fps;
    layer.iSpatialBitrate = layer.iMaxSpatialBitrate = cfg.iTargetBitrate = 8000000;
    layer.iVideoWidth = cfg.iPicWidth = width;
    layer.iVideoHeight = cfg.iPicHeight = height;
    layer.sSliceArgument.uiSliceMode = SM_FIXEDSLCNUM_SLICE;
    layer.sSliceArgument.uiSliceNum = cfg.iMultipleThreadIdc = 4;
    CHECK(!enc->InitializeExt(&cfg));
    return enc;
}

void encodeSoftware(ISVCEncoder *enc, const android_ycbcr &planes, uint8_t *uv,
                    uint64_t elapsed, unsigned &keys, uint64_t &bytes)
{
    auto *cb = static_cast<uint8_t *>(planes.cb);
    auto *cr = static_cast<uint8_t *>(planes.cr);
    auto *y = static_cast<uint8_t *>(planes.y);
    for (int row = 0; row < height / 2; ++row) {
        for (int col = 0; col < width / 2; ++col) {
            size_t idx = row * planes.cstride + col * planes.chroma_step;
            uv[row * width / 2 + col] = cb[idx];
            uv[(height / 2 + row) * width / 2 + col] = cr[idx];
        }
    }
    SSourcePicture frame{};
    frame.iPicWidth = width;
    frame.iPicHeight = height;
    frame.iColorFormat = videoFormatI420;
    frame.iStride[0] = planes.ystride;
    frame.iStride[1] = frame.iStride[2] = width / 2;
    frame.pData[0] = y;
    frame.pData[1] = uv;
    frame.pData[2] = uv + width * height / 4;
    frame.uiTimeStamp = elapsed / 1000000;
    SFrameBSInfo bs{};
    CHECK(!enc->EncodeFrame(&frame, &bs));
    CHECK(bs.iFrameSizeInBytes > 0 && bs.uiTimeStamp == frame.uiTimeStamp);
    CHECK(bs.eFrameType == videoFrameTypeIDR || bs.eFrameType == videoFrameTypeP);
    if (bs.eFrameType == videoFrameTypeIDR) ++keys;
    CHECK(keys);
    bytes += bs.iFrameSizeInBytes;
}

bool record(camera_module_t *module, unsigned id, unsigned videoWidth, unsigned videoHeight,
            bool hardware, bool direct, bool cameraApp, cros::cros_camera_hal_t *combined)
{
    Session state{};
    state.id = id;
    // With a single stream the compositor and encoder consume the same
    // NV12 surface. The video output is always the last (possibly only) one.
    state.outputs = combined ? 1 : 2;
    const unsigned video = state.outputs - 1;
    active = &state;
    auto *mgr = Manager::GetInstance();
    CHECK(mgr);
    hw_device_t *hw = nullptr;
    auto *device = id ? "1" : "0";
    if (combined) {
        CHECK(!combined->camera_device_open_ext(&module->common, device, &hw,
                                                cros::ClientType::kChrome));
    } else {
        CHECK(!module->common.methods->open(&module->common, device, &hw));
    }
    auto *cam = reinterpret_cast<camera3_device_t *>(hw);
    auto *ops = cam->ops;
    CHECK(!ops->initialize(cam, &callbacks));

    camera3_stream_t out[max_streams]{};
    camera3_stream_t *list[max_streams]{};
    for (unsigned i = 0; i < state.outputs; ++i) {
        list[i] = &out[i];
        out[i].width = i == video ? videoWidth : width;
        out[i].height = i == video ? videoHeight : height;
        out[i].format = i == video || cameraApp ? yuv_format : opaque_format;
        out[i].usage = i ? GRALLOC_USAGE_HW_VIDEO_ENCODER : GRALLOC_USAGE_HW_COMPOSER;
        if (combined) out[i].usage |= GRALLOC_USAGE_HW_VIDEO_ENCODER;
    }
    camera3_stream_configuration_t cfg{};
    cfg.num_streams = state.outputs;
    cfg.streams = list;
    CHECK(!ops->configure_streams(cam, &cfg));
    for (auto &slot : state.buffers) {
        for (unsigned i = 0; i < state.outputs; ++i) {
            uint32_t pitch = 0;
            CHECK(out[i].max_buffers >= max_requests);
            CHECK(!mgr->Allocate(out[i].width, out[i].height, out[i].format, out[i].usage,
                                 &slot.memory[i], &pitch));
            CHECK(slot.imported[i].copy(slot.memory[i]));
            if (&slot == &state.buffers[0]) describe(slot.memory[i]);
        }
    }
    auto *tpl = ops->construct_default_request_settings(cam, CAMERA3_TEMPLATE_VIDEO_RECORD);
    CHECK(tpl);
    auto *settings = clone_camera_metadata(tpl);
    CHECK(settings);
    camera_metadata_entry_t e{};
    int32_t bars = ANDROID_SENSOR_TEST_PATTERN_MODE_COLOR_BARS;
    CHECK(!find_camera_metadata_entry(settings, ANDROID_SENSOR_TEST_PATTERN_MODE, &e));
    CHECK(!update_camera_metadata_entry(settings, e.index, &bars, 1, nullptr));
    auto produce = [&] {
        for (unsigned n = 0; n < count; ++n) {
            timespec until{};
            CHECK(!clock_gettime(CLOCK_MONOTONIC, &until));
            until.tv_sec += 3;
            pthread_mutex_lock(&mutex);
            while (n >= state.completed + max_requests || n >= state.consumed + slots)
                CHECK(!pthread_cond_clockwait(&changed, &mutex, CLOCK_MONOTONIC, &until));
            pthread_mutex_unlock(&mutex);
            auto &slot = state.buffers[n % slots];
            camera3_stream_buffer_t bufs[max_streams]{};
            for (unsigned i = 0; i < state.outputs; ++i)
                bufs[i] = {&out[i], &slot.imported[i].handle, CAMERA3_BUFFER_STATUS_OK, -1, -1};
            camera3_capture_request_t req{};
            req.frame_number = n + 1;
            req.settings = n ? nullptr : settings;
            req.output_buffers = bufs;
            req.num_output_buffers = state.outputs;
            state.frames[n].submitted = now();
            CHECK(!ops->process_capture_request(cam, &req));
        }
    };
    std::optional<VenusRecord> venus;
    if (hardware) venus.emplace(videoWidth, videoHeight, direct, cameraApp);
    if (direct)
        for (unsigned i = 0; i < slots; ++i) venus->bind(i, state.buffers[i].memory[video]);
    auto *enc = hardware ? nullptr : encoder();
    unsigned keys = 0, gaps = 0;
    uint64_t first = 0, last = 0, longest = 0, bytes = 0;
    auto *uv = hardware ? nullptr : static_cast<uint8_t *>(malloc(width * height / 2));
    CHECK(hardware || (videoWidth == width && videoHeight == height && uv));
    pthread_t producer{};
    CHECK(!pthread_create(&producer, nullptr, [](void *arg) -> void * {
        (*static_cast<decltype(produce) *>(arg))();
        return nullptr;
    }, &produce));
    for (unsigned n = 0; n < count; ++n) {
        auto &slot = state.buffers[n % slots];
        timespec until{};
        CHECK(!clock_gettime(CLOCK_MONOTONIC, &until));
        until.tv_sec += 3;
        pthread_mutex_lock(&mutex);
        while (state.completed <= n)
            CHECK(!pthread_cond_clockwait(&changed, &mutex, CLOCK_MONOTONIC, &until));
        auto &timing = state.frames[n];
        uint64_t ts = timing.sensor;
        pthread_mutex_unlock(&mutex);
        timing.start = now();
        if (n == 0) {
            first = ts;
            if (combined)
                printf("Video first id=%u ns=%llu\n", id, (unsigned long long)ts);
        } else {
            longest = std::max(longest, ts - last);
            if (ts - last > 50000000) ++gaps;
        }
        last = ts;
        if (!direct || venus->expectsKey(n)) {
            android_ycbcr planes{};
            CHECK(!mgr->LockYCbCr(slot.memory[video], 0, 0, 0, videoWidth, videoHeight, &planes));
            CHECK(planes.y && planes.cb && planes.cr && planes.ystride >= videoWidth);
            CHECK((planes.chroma_step == 1 || planes.chroma_step == 2) &&
                  planes.cstride >= videoWidth / 2 * planes.chroma_step);
            if (venus) {
                if (venus->expectsKey(n)) venus->reference(planes);
                if (!direct) venus->copy(planes);
            } else {
                encodeSoftware(enc, planes, uv, ts - first, keys, bytes);
            }
            CHECK(!mgr->Unlock(slot.memory[video]));
        }
        if (venus) venus->submit(ts / 1000);
        timing.encoded = now();
        pthread_mutex_lock(&mutex);
        // On the direct path Venus still owns the buffer until OUTPUT
        // DQBUF. Only then may the producer schedule it for reuse.
        state.consumed = direct ? venus->released() : n + 1;
        pthread_cond_broadcast(&changed);
        pthread_mutex_unlock(&mutex);
    }
    CHECK(!pthread_join(producer, nullptr));
    CHECK(!ops->flush(cam));
    CHECK(!hw->close(hw));
    if (venus) {
        venus->complete(count);
        keys = venus->keys;
        bytes = venus->bytes;
    } else {
        CHECK(!enc->Uninitialize());
        WelsDestroySVCEncoder(enc);
        explicit_bzero(uv, width * height / 2);
        free(uv);
    }
    free_camera_metadata(settings);
    for (auto &slot : state.buffers)
        for (unsigned i = 0; i < state.outputs; ++i) CHECK(!mgr->Free(slot.memory[i]));
    active = nullptr;
    double rate = (count - 1) * 1.e9 / (last - first);
    if (combined) printf("Video last id=%u ns=%llu\n", id, (unsigned long long)last);
    printf("record id=%u preview+encode frames=%u fps=%.3f gaps=%u longest_ms=%.2f idr=%u bytes=%llu\n",
           id, count, rate, gaps, longest / 1.e6, keys, (unsigned long long)bytes);
    uint64_t age = 0, service = 0, wait = 0, encode = 0;
    unsigned slowest = 0, oldest = 0;
    unsigned reported = 0;
    for (unsigned i = 0; i < count; ++i) {
        const auto &t = state.frames[i];
        CHECK(t.sensor && t.notify >= t.sensor && t.submitted <= t.notify &&
              t.notify <= t.done && t.done <= t.start && t.start <= t.encoded);
        if (t.notify - t.sensor > age) {
            oldest = i;
            age = t.notify - t.sensor;
        }
        if (t.done - t.notify > service) {
            slowest = i;
            service = t.done - t.notify;
        }
        wait = std::max(wait, t.start - t.done);
        encode = std::max(encode, t.encoded - t.start);
        if (!i || t.sensor - state.frames[i - 1].sensor <= 50000000 || reported++ >= 4)
            continue;
        // These are monotonic deltas only. No image data or wall clock.
        for (unsigned k = i > 4 ? i - 4 : 0; k <= i; k++) {
            const auto &f = state.frames[k];
            printf("gap id=%u frame=%u interval=%.2f submitted_before=%.2f age=%.2f isp=%.2f wait=%.2f encode=%.2f\n",
                   id, k, k ? (f.sensor - state.frames[k - 1].sensor) / 1.e6 : 0.,
                   (int64_t(f.sensor) - int64_t(f.submitted)) / 1.e6, (f.notify - f.sensor) / 1.e6,
                   (f.done - f.notify) / 1.e6, (f.start - f.done) / 1.e6, (f.encoded - f.start) / 1.e6);
        }
    }
    printf("timing id=%u max_ms age=%.2f isp=%.2f wait=%.2f encode=%.2f\n",
           id, age / 1.e6, service / 1.e6, wait / 1.e6, encode / 1.e6);
    const auto &initial = state.frames[0];
    printf("startup id=%u first_ms age=%.2f isp=%.2f oldest_frame=%u slowest_frame=%u\n",
           id, (initial.notify - initial.sensor) / 1.e6, (initial.done - initial.notify) / 1.e6,
           oldest, slowest);
    bool valid = recording::verify(id, state.frames, cameraApp, hardware, keys, fps);
    return valid && rate > 28 && rate < 32 && !gaps;
}
} // namespace

int main(int argc, char **argv)
{
    setvbuf(stdout, nullptr, _IOLBF, 0);
    CHECK(argc == 2 || argc == 3);
    CHECK(cameraSandbox());
    bool hardware = argc == 3;
    bool shared = hardware && (!strcmp(argv[2], "--shared1080") || !strcmp(argv[2], "--shared720"));
    bool app = shared || (hardware && (!strcmp(argv[2], "--cca1080") || !strcmp(argv[2], "--cca720")));
    bool direct = app || (hardware && (!strcmp(argv[2], "--dmabuf1080") || !strcmp(argv[2], "--dmabuf720")));
    bool fhd = hardware && (!strcmp(argv[2], "--venus1080") || !strcmp(argv[2], "--dmabuf1080") ||
                            !strcmp(argv[2], "--cca1080") || !strcmp(argv[2], "--shared1080"));
    CHECK(!hardware || direct || fhd || !strcmp(argv[2], "--venus720"));
    unsigned videoWidth = fhd ? 1920 : width;
    unsigned videoHeight = fhd ? 1080 : height;
    auto *name = hardware ? "Venus H264" : "OpenH264";
    printf("preview=%ux%u video=%ux%u codec=%s\n", shared ? videoWidth : width,
           shared ? videoHeight : height, videoWidth, videoHeight, name);
    void *lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    CHECK(lib);
    auto *module = static_cast<camera_module_t *>(dlsym(lib, "HMI"));
    CHECK(module && !module->init() && module->get_number_of_cameras() == 2);
    cros::cros_camera_hal_t *combined = nullptr;
    if (shared) {
        combined = static_cast<cros::cros_camera_hal_t *>(dlsym(lib, CROS_CAMERA_HAL_INFO_SYM_AS_STR));
        CHECK(combined && combined->set_up && combined->tear_down && combined->camera_device_open_ext);
        combined->set_up(nullptr);
        puts("Chrome single stream HW_COMPOSER and HW_VIDEO_ENCODER");
    }
    bool rear = recording::camera == 1 || record(module, 0, videoWidth, videoHeight, hardware, direct, app, combined);
    bool front = recording::camera == 0 || record(module, 1, videoWidth, videoHeight, hardware, direct, app, combined);
    if (combined) combined->tear_down();
    CHECK(rear && front);
    printf("PASS sensor colour bars to Camera3 preview and %up %s\n", videoHeight, name);
    return 0;
}
