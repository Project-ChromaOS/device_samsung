// SPDX-License-Identifier: GPL-2.0-only
// Camera3 smoke test. No image files, logging limited to timings and statistics.
#include "metadata.h"
#include "encode.h"
#include "check-jpeg.h"
#include "imported-buffer.h"
#include "camera-sandbox.h"
#include <cros-camera/cros_camera_hal.h>
#include <errno.h>
#include <dlfcn.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <jpeglib.h>

using namespace t733;
using Manager = cros::CameraBufferManager;
namespace {
pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t ready = PTHREAD_COND_INITIALIZER;
uint32_t done;
uint64_t shutter, last;
int requested, failed, bytes, iso;
int64_t exposure;
Thumbnail thumbnail;
int32_t jpeg_angle;
int af_state, ae_state, lens_state, af_mode;
int ae_mode, awb_mode, awb_state, af_trigger, ae_trigger;
int banding_result, awb_result;
float focus_distance;
int32_t ae_region[5], af_region[5];

bool put(camera_metadata_t *dst, uint32_t tag, const void *data, size_t count = 1)
{
    camera_metadata_entry_t e{};
    return !find_camera_metadata_entry(dst, tag, &e) &&
           !update_camera_metadata_entry(dst, e.index, data, count, nullptr);
}

int getByte(const camera_metadata_t *src, uint32_t tag)
{
    camera_metadata_ro_entry_t e{};
    if (find_camera_metadata_ro_entry(src, tag, &e) || e.count != 1 || e.type != TYPE_BYTE)
        return -1;
    return e.data.u8[0];
}

#define TEST(expr) do { if (!(expr)) { \
    printf("test-hal failure line %d: %s\n", __LINE__, #expr); return 1; } } while (0)
#define REQUIRE(expr) do { if (!(expr)) { \
    printf("test-hal callback error line %d: %s\n", __LINE__, #expr); ++failed; } } while (0)

void notify(const camera3_callback_ops *, const camera3_notify_msg_t *msg)
{
    if (msg->type == CAMERA3_MSG_SHUTTER) {
        shutter = msg->message.shutter.timestamp;
        REQUIRE(shutter > last);
    } else {
        printf("error frame %u code %d\n", msg->message.error.frame_number, msg->message.error.error_code);
        ++failed;
    }
}

void finish(const camera3_callback_ops *, const camera3_capture_result_t *r)
{
    pthread_mutex_lock(&lock);
    REQUIRE(r->result && r->partial_result == 1);
    REQUIRE(int(r->num_output_buffers) == requested);
    bool photo = false;
    for (unsigned i = 0; i < r->num_output_buffers; ++i) {
        auto &out = r->output_buffers[i];
        photo |= out.stream->format == jpeg_format;
        REQUIRE(out.status == CAMERA3_BUFFER_STATUS_OK);
        REQUIRE(out.acquire_fence == -1 && out.release_fence == -1);
    }
    if (r->result) {
        camera_metadata_ro_entry_t e{};
        REQUIRE(!validate_camera_metadata_structure(r->result, nullptr));
        af_state = getByte(r->result, ANDROID_CONTROL_AF_STATE);
        ae_state = getByte(r->result, ANDROID_CONTROL_AE_STATE);
        lens_state = getByte(r->result, ANDROID_LENS_STATE);
        af_mode = getByte(r->result, ANDROID_CONTROL_AF_MODE);
        REQUIRE(af_state >= 0 && ae_state >= 0 && lens_state >= 0 && af_mode >= 0);
        ae_mode = getByte(r->result, ANDROID_CONTROL_AE_MODE);
        awb_mode = getByte(r->result, ANDROID_CONTROL_AWB_MODE);
        awb_state = getByte(r->result, ANDROID_CONTROL_AWB_STATE);
        banding_result = getByte(r->result, ANDROID_CONTROL_AE_ANTIBANDING_MODE);
        awb_result = getByte(r->result, ANDROID_CONTROL_AWB_LOCK);
        af_trigger = getByte(r->result, ANDROID_CONTROL_AF_TRIGGER);
        ae_trigger = getByte(r->result, ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER);
        auto getRegion = [&](uint32_t tag, int32_t (&area)[5]) {
            memset(area, 0, sizeof(area));
            if (!find_camera_metadata_ro_entry(r->result, tag, &e)) {
                REQUIRE(e.type == TYPE_INT32 && e.count == 5);
                if (e.type == TYPE_INT32 && e.count == 5)
                    memcpy(area, e.data.i32, sizeof(area));
            }
        };
        getRegion(ANDROID_CONTROL_AE_REGIONS, ae_region);
        getRegion(ANDROID_CONTROL_AF_REGIONS, af_region);
        REQUIRE(!find_camera_metadata_ro_entry(r->result, ANDROID_SENSOR_TEST_PATTERN_MODE, &e)
                && e.count == 1 && e.data.i32[0] == ANDROID_SENSOR_TEST_PATTERN_MODE_COLOR_BARS);
        if (!find_camera_metadata_ro_entry(r->result, ANDROID_LENS_FOCUS_DISTANCE, &e))
            focus_distance = e.data.f[0];
        else ++failed;
        if (!find_camera_metadata_ro_entry(r->result, ANDROID_SENSOR_TIMESTAMP, &e)) {
            REQUIRE(uint64_t(e.data.i64[0]) == shutter);
        } else ++failed;
        auto field = [&](uint32_t tag, uint8_t type, size_t n) {
            return !find_camera_metadata_ro_entry(r->result, tag, &e) &&
                   e.type == type && e.count == n;
        };
        exposure = field(ANDROID_SENSOR_EXPOSURE_TIME, TYPE_INT64, 1) ? e.data.i64[0] : 0;
        iso = field(ANDROID_SENSOR_SENSITIVITY, TYPE_INT32, 1) ? e.data.i32[0] : 0;
        REQUIRE(exposure > 0 && iso > 0);
        bytes = field(ANDROID_JPEG_SIZE, TYPE_INT32, 1) ? e.data.i32[0] : -1;
        REQUIRE(photo ? bytes > 0 : bytes == 0);
        jpeg_angle = field(ANDROID_JPEG_ORIENTATION, TYPE_INT32, 1) ? e.data.i32[0] : -1;
        REQUIRE(jpeg_angle >= 0 && jpeg_angle < 360 && jpeg_angle % 90 == 0);
        int q = getByte(r->result, ANDROID_JPEG_THUMBNAIL_QUALITY);
        REQUIRE(q > 0 && q <= 100);
        if (field(ANDROID_JPEG_THUMBNAIL_SIZE, TYPE_INT32, 2)) {
            thumbnail = {e.data.i32[0], e.data.i32[1], uint8_t(q)};
            REQUIRE(thumbnail.supported());
        } else ++failed;
    }
    last = shutter;
    done = r->frame_number;
    pthread_cond_signal(&ready);
    pthread_mutex_unlock(&lock);
}
const camera3_callback_ops_t cb{finish, notify};

int inspect(Manager *manager, buffer_handle_t handle, camera3_stream_t &s,
            unsigned exif = 1, int sensor = -1)
{
    unsigned planes = Manager::GetNumPlanes(handle);
    if (s.format == jpeg_format) {
        size_t size = Manager::GetWidth(handle);
        TEST(size >= sizeof(camera3_jpeg_blob_t) && size <= Manager::GetPlaneSize(handle, 0));
        void *addr = nullptr;
        TEST(!manager->Lock(handle, 0, 0, 0, 0, 0, &addr));
        const auto *p = static_cast<uint8_t *>(addr);
        camera3_jpeg_blob_t end{};
        memcpy(&end, p + size - sizeof(end), sizeof(end));
        TEST(end.jpeg_blob_id == CAMERA3_JPEG_BLOB_ID && int(end.jpeg_size) == bytes);
        TEST(bytes > 200 && bytes <= int(size - sizeof(end)));
        TEST(p[0] == 0xff && p[1] == 0xd8 && p[bytes - 1] == 0xd9);
        constexpr unsigned orientations[] = {1,6,3,8};
        TEST(sensor == 0 || sensor == 1);
        TEST(jpeg_angle >= 0 && jpeg_angle < 360 && orientations[jpeg_angle/90] == exif);
        unsigned length = 0;
        TEST(checkjpeg::verify(p, bytes, s.width, s.height, exif, sensor,
                               exposure, iso, thumbnail, &length));
        printf("JPEG thumbnail camera=%d size=%dx%d bytes=%u quality=%u exif=%u\n",
               sensor, thumbnail.w, thumbnail.h, length, unsigned(thumbnail.quality), exif);
        jpeg_decompress_struct dec{};
        jpeg_error_mgr err{};
        dec.err = jpeg_std_error(&err);
        jpeg_create_decompress(&dec);
        jpeg_mem_src(&dec, p, bytes);
        TEST(jpeg_read_header(&dec, TRUE) == JPEG_HEADER_OK);
        TEST(dec.image_width == s.width && dec.image_height == s.height);
        jpeg_start_decompress(&dec);
        TEST(dec.output_width <= max_width && dec.output_components == 3);
        unsigned char row[max_width * 3];
        while (dec.output_scanline < dec.output_height) {
            JSAMPROW ptr = row;
            TEST(jpeg_read_scanlines(&dec, &ptr, 1) == 1);
        }
        TEST(jpeg_finish_decompress(&dec) && !err.num_warnings);
        jpeg_destroy_decompress(&dec);
        printf("jpeg decoded %ux%u bytes=%d exif=%u\n", s.width, s.height, bytes, exif);
    } else if (planes > 1) {
        android_ycbcr layout{};
        TEST(!manager->LockYCbCr(handle, 0, 0, 0, s.width, s.height, &layout));
        auto *y = static_cast<uint8_t *>(layout.y);
        uint64_t sum = 0;
        unsigned lo = 255, hi = 0;
        for (unsigned i = 0; i < s.height; ++i) {
            for (unsigned j = 0; j < s.width; ++j) {
                unsigned value = y[i * layout.ystride + j];
                sum += value;
                if (value < lo) lo = value;
                if (value > hi) hi = value;
            }
        }
        printf("Y %ux%u mean=%" PRIu64 " range=%u..%u step=%zu\n", s.width, s.height,
               sum/(s.width*s.height), lo, hi, layout.chroma_step);
        TEST(lo >= 16 && hi <= 235 && hi > lo);
    } else {
        void *addr = nullptr;
        TEST(!manager->Lock(handle, 0, 0, 0, s.width, s.height, &addr));
        auto *p = static_cast<uint8_t *>(addr);
        TEST(p[3] == 255 && p[s.width * 4 - 1] == 255);
        puts("RGBX readback OK");
    }
    TEST(!manager->Unlock(handle));
    return 0;
}

int preview(camera3_device_t *cam, unsigned &num, bool multi, bool rear)
{
    auto *mgr = Manager::GetInstance();
    TEST(mgr);
    auto *ops = cam->ops;
    camera3_stream_t s[3]{};
    camera3_stream_t *p[] = {&s[0], &s[1], &s[2]};
    s[0].width = multi ? width : 640;
    s[0].height = multi ? height : 480;
    s[0].format = yuv_format;
    s[1].width = 640;
    s[1].height = 360;
    s[1].format = opaque_format;
    s[2].width = width;
    s[2].height = height;
    s[2].format = jpeg_format;
    s[2].data_space = HAL_DATASPACE_V0_JFIF;
    camera3_stream_configuration_t cfg{};
    cfg.num_streams = multi ? 3 : 1;
    cfg.streams = p;
    for (auto &stream : s) stream.usage = GRALLOC_USAGE_SW_READ_OFTEN;
    TEST(!ops->configure_streams(cam, &cfg));
    buffer_handle_t handles[3]{};
    camera3_stream_buffer_t bufs[3]{};
    for (unsigned i = 0; i < cfg.num_streams; ++i) {
        uint32_t pitch = 0;
        unsigned w = i == 2 ? jpegCapacity(!rear) : s[i].width;
        unsigned h = i == 2 ? 1 : s[i].height;
        TEST(!mgr->Allocate(w, h, s[i].format, s[i].usage, &handles[i], &pitch));
        printf("buffer hal=%d drm=%08x planes=%u size=%zu\n", s[i].format,
               Manager::GetDrmPixelFormat(handles[i]), Manager::GetNumPlanes(handles[i]),
               Manager::GetPlaneSize(handles[i], 0));
        bufs[i] = {&s[i], &handles[i], CAMERA3_BUFFER_STATUS_OK, -1, -1};
    }
    auto *preview = ops->construct_default_request_settings(cam, CAMERA3_TEMPLATE_PREVIEW);
    auto *still = ops->construct_default_request_settings(cam, CAMERA3_TEMPLATE_STILL_CAPTURE);
    TEST(preview && still);
    auto *repeating = clone_camera_metadata(preview);
    auto *capture = clone_camera_metadata(still);
    TEST(repeating && capture);
    int32_t bars = ANDROID_SENSOR_TEST_PATTERN_MODE_COLOR_BARS;
    TEST(put(repeating, ANDROID_SENSOR_TEST_PATTERN_MODE, &bars));
    TEST(put(capture, ANDROID_SENSOR_TEST_PATTERN_MODE, &bars));
    TEST(getByte(repeating, ANDROID_CONTROL_AF_MODE) ==
         (rear ? ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE : ANDROID_CONTROL_AF_MODE_OFF));
    uint8_t automatic = ANDROID_CONTROL_AF_MODE_AUTO, off = ANDROID_CONTROL_AF_MODE_OFF;
    uint8_t start = ANDROID_CONTROL_AF_TRIGGER_START, cancel = ANDROID_CONTROL_AF_TRIGGER_CANCEL;
    uint8_t lockExposure = ANDROID_CONTROL_AE_LOCK_ON;
    int32_t roi[] = {816, 612, 2448, 1836, 1};
    float close = maxFocus;
    bool moving = false, scanning = false, locked = false;
    int frames = multi ? 48 : 12;
    uint8_t banding = ANDROID_CONTROL_AE_ANTIBANDING_MODE_50HZ;
    uint8_t awb = ANDROID_CONTROL_AWB_LOCK_OFF;
    uint64_t first = 0;
    for (int i = 0; i < frames; ++i) {
        camera3_capture_request_t req{};
        req.frame_number = ++num;
        bool photo = multi && i == frames - 1;
        req.settings = photo ? capture : (i ? nullptr : repeating);
        // Switch only in single-stream preview. Null settings must repeat
        // both controls, including AWB lock independently of AE.
        if (!multi && (i == 2 || i == 5 || i == 9)) {
            banding = i == 2 ? ANDROID_CONTROL_AE_ANTIBANDING_MODE_OFF :
                      i == 5 ? ANDROID_CONTROL_AE_ANTIBANDING_MODE_60HZ :
                               ANDROID_CONTROL_AE_ANTIBANDING_MODE_50HZ;
            awb = i != 9;
            uint8_t pre = i == 2 ? ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER_START :
                          i == 5 ? ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER_CANCEL :
                                   ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER_IDLE;
            TEST(put(repeating, ANDROID_CONTROL_AE_ANTIBANDING_MODE, &banding));
            TEST(put(repeating, ANDROID_CONTROL_AWB_LOCK, &awb));
            TEST(put(repeating, ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER, &pre));
            req.settings = repeating;
        }
        if (rear && multi && i == 2) {
            TEST(put(repeating, ANDROID_CONTROL_AF_MODE, &automatic));
            TEST(put(repeating, ANDROID_CONTROL_AF_TRIGGER, &start));
            TEST(put(repeating, ANDROID_CONTROL_AF_REGIONS, roi, 5));
            TEST(put(repeating, ANDROID_CONTROL_AE_REGIONS, roi, 5));
            req.settings = repeating;
        }
        if (rear && multi && i == 44) {
            TEST(put(repeating, ANDROID_CONTROL_AF_TRIGGER, &cancel));
            TEST(put(repeating, ANDROID_CONTROL_AE_LOCK, &lockExposure));
            req.settings = repeating;
        }
        if (rear && !multi && !i) {
            TEST(put(repeating, ANDROID_CONTROL_AF_MODE, &off));
            TEST(put(repeating, ANDROID_LENS_FOCUS_DISTANCE, &close));
        }
        req.output_buffers = bufs;
        req.num_output_buffers = photo ? 3 : multi ? 2 : 1;
        requested = req.num_output_buffers;
        TEST(!ops->process_capture_request(cam, &req));
        pthread_mutex_lock(&lock);
        timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_sec += 3;
        int ret = 0;
        while (done != num && ret == 0) ret = pthread_cond_timedwait(&ready, &lock, &until);
        pthread_mutex_unlock(&lock);
        TEST(!ret && done == num && !failed);
        TEST(banding_result == banding && awb_result == awb);
        if (!multi) {
            int expected = i == 2 ? ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER_START :
                           i == 5 ? ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER_CANCEL :
                                    ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER_IDLE;
            TEST(ae_trigger == expected);
            if (i == 2) TEST(ae_state == ANDROID_CONTROL_AE_STATE_PRECAPTURE);
            if (i == 5) TEST(ae_state == ANDROID_CONTROL_AE_STATE_INACTIVE);
            if (i > 5) TEST(ae_state != ANDROID_CONTROL_AE_STATE_PRECAPTURE);
        }
        TEST((awb_state == ANDROID_CONTROL_AWB_STATE_LOCKED) == bool(awb));
        if (awb) TEST(ae_state != ANDROID_CONTROL_AE_STATE_LOCKED);
        if (i == 0) first = last;
        if (rear && multi && i >= 2 && i < 44) {
            TEST(af_mode == ANDROID_CONTROL_AF_MODE_AUTO);
            moving |= lens_state == ANDROID_LENS_STATE_MOVING;
            scanning |= af_state == ANDROID_CONTROL_AF_STATE_ACTIVE_SCAN;
            // A sensor test pattern cannot become optically sharper.
            locked |= af_state == ANDROID_CONTROL_AF_STATE_NOT_FOCUSED_LOCKED;
        }
        if (rear && multi && i == 44) {
            printf("Focus moving=%d scan=%d low-contrast lock=%d\n", moving, scanning, locked);
            TEST(moving && scanning && locked);
            TEST(af_state == ANDROID_CONTROL_AF_STATE_INACTIVE);
            TEST(ae_state == ANDROID_CONTROL_AE_STATE_LOCKED);
            puts("PASS touch AF, cancel and exposure lock on sensor bars");
        }
        if (rear && !multi && i == 10) {
            TEST(af_state == ANDROID_CONTROL_AF_STATE_INACTIVE && focus_distance == maxFocus);
            TEST(lens_state == ANDROID_LENS_STATE_STATIONARY);
            puts("PASS manual lens distance");
        }
        if (!rear) TEST(af_state == ANDROID_CONTROL_AF_STATE_INACTIVE && focus_distance == 0.f);
        if (i == frames - 1) {
            printf("preview frames=%d fps=%.3f exposure_us=%" PRId64 " iso=%d\n",
                   frames, (frames-1)*1e9/(last-first), exposure/1000, iso);
            if (multi) TEST(thumbnail.w == 160 && thumbnail.h == 120 && thumbnail.quality == 90);
            for (unsigned j = 0; j < cfg.num_streams; ++j)
                TEST(!inspect(mgr,handles[j],s[j],1,!rear));
        }
    }
    if (!multi) {
        printf("PASS metering camera=%d modes=50,off,60,50 AWB=0,1,1,0 repeated=8\n", !rear);
        printf("PASS precapture camera=%d START and CANCEL each consumed once\n", !rear);
    }
    free_camera_metadata(repeating);
    free_camera_metadata(capture);
    TEST(!ops->flush(cam));
    for (unsigned i = 0; i < cfg.num_streams; ++i) TEST(!mgr->Free(handles[i]));
    return 0;
}
int64_t now()
{
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

// Model the actual ChromeOS open callback and a tap near each edge of the
// visible image. Reuse null controls once to catch repeated transformations.
int tap(camera_module_t *module, cros::cros_camera_hal_t *ext, unsigned &num,
        cros::ClientType client, bool front)
{
    const bool chrome = client == cros::ClientType::kChrome ||
                        client == cros::ClientType::kAshChrome ||
                        client == cros::ClientType::kLacrosChrome;
    hw_device_t *hw = nullptr;
    const char *name = front ? "1" : "0";
    if (client == cros::ClientType::kUnknown)
        TEST(!module->common.methods->open(&module->common, name, &hw));
    else
        TEST(!ext->camera_device_open_ext(&module->common, name, &hw, client));
    auto *cam = reinterpret_cast<camera3_device_t *>(hw);
    auto *ops = cam->ops;
    auto *mgr = Manager::GetInstance();
    TEST(mgr && !ops->initialize(cam, &cb));
    const auto *tpl = ops->construct_default_request_settings(cam, CAMERA3_TEMPLATE_PREVIEW);
    TEST(tpl);
    auto *controls = clone_camera_metadata(tpl);
    int32_t bars = ANDROID_SENSOR_TEST_PATTERN_MODE_COLOR_BARS;
    uint8_t off = ANDROID_CONTROL_AF_MODE_OFF;
    TEST(controls && put(controls, ANDROID_SENSOR_TEST_PATTERN_MODE, &bars));
    TEST(put(controls, ANDROID_CONTROL_AF_MODE, &off));
    camera3_stream_t preview{}, other{};
    camera3_stream_t *streams[] = {&preview, &other};
    for (int pass = 0; pass < (client == cros::ClientType::kChrome ? 4 : 1); ++pass) {
        preview.width = pass == 3 ? 1920 : 1280;
        preview.height = pass == 3 ? 1080 : pass == 1 ? 960 : 720;
        preview.format = yuv_format;
        preview.usage = GRALLOC_USAGE_HW_COMPOSER;
        other.width = 640;
        other.height = 480;
        other.format = pass == 2 ? yuv_format : jpeg_format;
        other.data_space = pass == 2 ? HAL_DATASPACE_UNKNOWN : HAL_DATASPACE_V0_JFIF;
        other.usage = GRALLOC_USAGE_SW_READ_OFTEN;
        camera3_stream_configuration_t cfg{};
        cfg.num_streams = pass == 3 ? 1 : 2;
        cfg.streams = streams;
        TEST(!ops->configure_streams(cam, &cfg));
        buffer_handle_t handle{};
        uint32_t pitch = 0;
        TEST(!mgr->Allocate(preview.width, preview.height, preview.format,
                            preview.usage, &handle, &pitch));
        camera3_stream_buffer_t out{&preview, &handle, CAMERA3_BUFFER_STATUS_OK, -1, -1};
        for (int frame = 0; frame < 4; ++frame) {
            const bool bottom = frame >= 2;
            int32_t area[] = {front ? 1176 : 1482, bottom ? (front ? 1726 : 2175) : 0,
                              front ? 1414 : 1780, bottom ? (front ? 1943 : 2447) :
                              (front ? 216 : 271), 1};
            TEST(put(controls, ANDROID_CONTROL_AE_REGIONS, area, 5));
            if (!front) TEST(put(controls, ANDROID_CONTROL_AF_REGIONS, area, 5));
            camera3_capture_request_t req{};
            req.frame_number = ++num;
            req.settings = frame % 2 ? nullptr : controls;
            req.output_buffers = &out;
            req.num_output_buffers = requested = 1;
            TEST(!ops->process_capture_request(cam, &req));
            pthread_mutex_lock(&lock);
            timespec until;
            clock_gettime(CLOCK_REALTIME, &until);
            until.tv_sec += 3;
            int ret = 0;
            while (done != num && !ret) ret = pthread_cond_timedwait(&ready, &lock, &until);
            pthread_mutex_unlock(&lock);
            TEST(!ret && done == num && !failed);
            if (chrome && (pass == 0 || pass == 3)) {
                area[1] = bottom ? (front ? 1537 : 1937) : (front ? 243 : 306);
                area[3] = bottom ? (front ? 1701 : 2142) : (front ? 405 : 510);
            }
            TEST(!memcmp(ae_region, area, sizeof(area)));
            if (!front) TEST(!memcmp(af_region, area, sizeof(area)));
            else TEST(!af_region[4] && af_state == ANDROID_CONTROL_AF_STATE_INACTIVE);
        }
        TEST(!ops->flush(cam) && !mgr->Free(handle));
        printf("PASS tap client=%d camera=%d pass=%d preview=%ux%u repeats=2\n",
               int(client), front, pass, preview.width, preview.height);
    }
    free_camera_metadata(controls);
    TEST(!hw->close(hw));
    return 0;
}

// Reproduce Chromium's stream usages, maximum-size BLOB and a still captured
// while preview is running. The image source is the hardware test pattern.
int stills(camera3_device_t *cam, unsigned &num, int id,
           const camera_metadata_t *info, bool wide, bool video = false)
{
    const Mode active = readout(id, Readout::full);
    camera_metadata_ro_entry_t e{};
    TEST(!find_camera_metadata_ro_entry(info, ANDROID_SENSOR_INFO_ACTIVE_ARRAY_SIZE, &e));
    TEST(e.count == 4 && e.data.i32[2] == int(active.w) && e.data.i32[3] == int(active.h));
    TEST(!find_camera_metadata_ro_entry(info, ANDROID_JPEG_MAX_SIZE, &e));
    TEST(e.count == 1 && e.data.i32[0] == jpegCapacity(id));
    unsigned capacity = e.data.i32[0];
    TEST(!find_camera_metadata_ro_entry(info, ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS, &e));
    bool present = false;
    unsigned photoHeight = wide ? active.w * 9 / 16 : active.h;
    for (size_t i = 0; i+3 < e.count; i += 4) {
        auto p = e.data.i32 + i;
        if (p[0] == jpeg_format && p[1] == int(active.w) && p[2] == int(photoHeight) &&
            p[3] == ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT) present = true;
    }
    TEST(present);
    camera3_stream_t s[3]{};
    camera3_stream_t *streams[] = {s,s+1,s+2};
    s[0].width = 1280;
    s[0].height = video ? 720 : 960;
    s[0].format = yuv_format;
    s[0].usage = GRALLOC_USAGE_HW_COMPOSER;
    s[1].width = video ? 1920 : 1280;
    s[1].height = video ? 1080 : 720;
    s[1].format = yuv_format;
    s[1].usage = GRALLOC_USAGE_HW_VIDEO_ENCODER;
    s[2].width = active.w;
    s[2].height = photoHeight;
    s[2].format = jpeg_format;
    camera3_stream_configuration_t cfg{};
    cfg.streams = streams;
    cfg.num_streams = 3;
    auto *ops = cam->ops;
    auto *mgr = Manager::GetInstance();
    TEST(!ops->configure_streams(cam, &cfg));
    buffer_handle_t handles[3]{};
    ImportedBuffer imports[3];
    camera3_stream_buffer_t bufs[3]{};
    for (unsigned n = 0; n < 3; ++n) {
        uint32_t stride = 0;
        // Deliberately request one row with trailing alignment padding.
        unsigned w = n == 2 ? capacity - (wide ? 12 : 0) : s[n].width;
        unsigned h = n == 2 ? 1 : s[n].height;
        TEST(!mgr->Allocate(w, h, s[n].format, s[n].usage, &handles[n], &stride));
        TEST(Manager::GetWidth(handles[n]) == w && Manager::GetHeight(handles[n]) == h);
        printf("native buffer %ux%u usage=%x format=%d DRM=%08x plane=%zu\n",
               w,h,s[n].usage,s[n].format,Manager::GetDrmPixelFormat(handles[n]),
               Manager::GetPlaneSize(handles[n],0));
        TEST(imports[n].copy(handles[n]));
        bufs[n] = {s+n,&imports[n].handle,CAMERA3_BUFFER_STATUS_OK,-1,-1};
    }
    int32_t pattern = ANDROID_SENSOR_TEST_PATTERN_MODE_COLOR_BARS;
    auto *settings = clone_camera_metadata(ops->construct_default_request_settings(
                                               cam, CAMERA3_TEMPLATE_PREVIEW));
    TEST(settings);
    uint8_t off = ANDROID_CONTROL_AF_MODE_OFF, lock_ae = ANDROID_CONTROL_AE_LOCK_ON;
    float distance = 5.f;
    const int32_t small[] = {160, wide ? 90 : 120};
    TEST(put(settings, ANDROID_JPEG_THUMBNAIL_SIZE, small, 2));
    TEST(put(settings, ANDROID_SENSOR_TEST_PATTERN_MODE, &pattern));
    TEST(put(settings, ANDROID_CONTROL_AF_MODE, &off));
    TEST(put(settings, ANDROID_CONTROL_AE_LOCK, &lock_ae));
    if (!id) TEST(put(settings, ANDROID_LENS_FOCUS_DISTANCE, &distance));
    uint64_t first = 0, max_gap = 0;
    int64_t begin = 0;
    unsigned gaps = 0;
    // Do not print from inside the measured interval. This client waits
    // for the preceding result before handing the same buffers back.
    struct Timing { int64_t submit, stamp, received; };
    constexpr int burst = 256;
    Timing timing[burst]{};
    const int frames = video ? burst : wide ? 10 : 36;
    for (int i = 0; i < frames+5; ++i) {
        bool photo = i == frames || (!wide && i == frames+1);
        // Match Chrome's JPEG request at display rotations 0, 90 and 180.
        int display = wide ? 180 : i == frames + 1 ? 90 : 0;
        int32_t orientation = (sensors[id].rotation + (id ? display : -display) + 360) % 360;
        unsigned exif = wide ? 3 : display == 0 ? 1 : id ? 6 : 8;
        TEST(put(settings, ANDROID_JPEG_ORIENTATION, &orientation));
        uint8_t intent = photo ? ANDROID_CONTROL_CAPTURE_INTENT_STILL_CAPTURE :
                                 ANDROID_CONTROL_CAPTURE_INTENT_PREVIEW;
        if (video) intent = photo ? ANDROID_CONTROL_CAPTURE_INTENT_VIDEO_SNAPSHOT :
                                    ANDROID_CONTROL_CAPTURE_INTENT_VIDEO_RECORD;
        TEST(put(settings, ANDROID_CONTROL_CAPTURE_INTENT, &intent));
        camera3_capture_request_t req{};
        req.frame_number = ++num;
        req.settings = settings;
        req.output_buffers = bufs;
        req.num_output_buffers = requested = photo ? 3 : 2;
        if (video && i < frames && (i%16 == 2 || i%16 == 3)) {
            // Alternate preview-only and video-only requests in a dual stream.
            req.output_buffers = bufs+(i%16 == 3);
            req.num_output_buffers = requested = 1;
        }
        bytes = 0;
        int64_t start = now();
        uint64_t previous = last;
        TEST(!ops->process_capture_request(cam, &req));
        pthread_mutex_lock(&lock);
        timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_sec += 4;
        int ret = 0;
        while (done != num && ret == 0) ret = pthread_cond_timedwait(&ready, &lock, &until);
        pthread_mutex_unlock(&lock);
        TEST(!ret && done == num && !failed);
        const int64_t end = now();
        if (video && i < frames) timing[i] = {start, int64_t(last), end};
        if (i == 1) { first = last; begin = end; }
        if (i > 1 && i < frames) {
            auto diff = last-previous;
            if (diff > max_gap) max_gap = diff;
            if (diff > 50000000) ++gaps;
        }
        if (i >= 6 && !id) {
            TEST(lens_state == ANDROID_LENS_STATE_STATIONARY);
            TEST(focus_distance > 4.9f && focus_distance < 5.1f);
        }
        TEST(ae_state == ANDROID_CONTROL_AE_STATE_LOCKED);
        TEST(exposure >= 9900000 && exposure <= 10100000);
        if (i == frames-1) {
            printf("native dual id=%d frames=%d fps=%.3f\n",id,frames,(frames-2)*1.e9/(last-first));
            if (video)
                printf("video dual id=%d delivered_fps=%.3f gaps=%u longest_ms=%.2f\n",
                       id,(frames-2)*1.e9/(end-begin),gaps,max_gap/1.e6);
            for (int n = 0; n < 2; ++n) TEST(!inspect(mgr,handles[n],s[n]));
        }
        if (photo || i == frames + (wide ? 1 : 2)) {
            printf("native id=%d photo=%d latency_ms=%.2f exposure_ns=%" PRId64 " focus=%.2f\n",
                   id,photo,(now()-start)/1.e6,exposure,focus_distance);
            if (photo) {
                TEST(thumbnail.w == small[0] && thumbnail.h == small[1] && thumbnail.quality == 90);
                TEST(!inspect(mgr,handles[2],s[2],exif,id));
            }
        }
    }
    if (video) {
        const int64_t zero = timing[0].submit;
        for (int i = 0; i < frames; ++i) {
            const auto &t = timing[i];
            TEST(t.submit >= zero && t.stamp >= zero && t.received >= t.stamp &&
                 t.received >= t.submit && (!i || t.submit >= timing[i-1].received));
            if (i % 16 == 0) printf("dual-time id=%d start=%d", id, i);
            printf(" %" PRId64 "/%" PRId64 "/%" PRId64,
                   t.submit-zero, t.stamp-zero, t.received-zero);
            if (i % 16 == 15) putchar('\n');
        }
    }
    TEST(!ops->flush(cam));
    free_camera_metadata(settings);
    for (auto handle : handles) TEST(!mgr->Free(handle));
    printf("PASS DMA-BUF import id=%d wide=%d, two YUV and one JPEG\n",id,wide);
    printf("PASS native id=%d JPEG %ux%u, AE, lens hold and preview resume\n",
           id,s[2].width,s[2].height);
    return 0;
}

// Exercise every advertised output with the buffer capacity and usage
// conventions of each client. The actual allocation and import are local
// to the Camera3 sandbox, not a logged-in Chrome or Android session.
int formats(camera_module_t *module, cros::cros_camera_hal_t *ext, unsigned &num,
            int id, cros::ClientType client)
{
    camera_info_t info{};
    TEST(!module->get_camera_info(id, &info));
    camera_metadata_ro_entry_t cfgs{}, times{}, stalls{}, limit{};
    auto entry = [&](unsigned tag, camera_metadata_ro_entry_t *e) {
        return !find_camera_metadata_ro_entry(info.static_camera_characteristics, tag, e);
    };
    TEST(entry(ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS, &cfgs));
    TEST(entry(ANDROID_SCALER_AVAILABLE_MIN_FRAME_DURATIONS, &times));
    TEST(entry(ANDROID_SCALER_AVAILABLE_STALL_DURATIONS, &stalls));
    TEST(entry(ANDROID_JPEG_MAX_SIZE, &limit));
    camera_metadata_ro_entry_t sizes{};
    constexpr int32_t expected[] = {0,0,160,90,160,120};
    TEST(entry(ANDROID_JPEG_AVAILABLE_THUMBNAIL_SIZES, &sizes));
    TEST(sizes.type == TYPE_INT32 && sizes.count == 6 &&
         !memcmp(sizes.data.i32, expected, sizeof(expected)));
    TEST(cfgs.type == TYPE_INT32 && cfgs.count == 26*4);
    TEST(times.type == TYPE_INT64 && times.count == cfgs.count);
    TEST(stalls.type == TYPE_INT64 && stalls.count == cfgs.count);
    TEST(limit.type == TYPE_INT32 && limit.count == 1 && limit.data.i32[0] == jpegCapacity(id));
    const unsigned maximum = limit.data.i32[0];
    const Mode full = readout(id, Readout::full);
    const bool android = client == cros::ClientType::kAndroid;
    auto *mgr = Manager::GetInstance();
    hw_device_t *hw = nullptr;
    TEST(mgr && ext->camera_device_open_ext);
    TEST(!ext->camera_device_open_ext(&module->common, id ? "1" : "0", &hw, client));
    auto *cam = reinterpret_cast<camera3_device_t *>(hw);
    auto *ops = cam->ops;
    TEST(!ops->initialize(cam, &cb));
    const auto *tpl = ops->construct_default_request_settings(cam, CAMERA3_TEMPLATE_STILL_CAPTURE);
    TEST(tpl);
    auto *settings = clone_camera_metadata(tpl);
    const int32_t bars = ANDROID_SENSOR_TEST_PATTERN_MODE_COLOR_BARS;
    const uint8_t off = ANDROID_CONTROL_AF_MODE_OFF, ae = ANDROID_CONTROL_AE_LOCK_ON, quality = 100;
    TEST(settings && put(settings, ANDROID_SENSOR_TEST_PATTERN_MODE, &bars));
    TEST(put(settings, ANDROID_CONTROL_AF_MODE, &off));
    TEST(put(settings, ANDROID_CONTROL_AE_LOCK, &ae));
    TEST(put(settings, ANDROID_JPEG_QUALITY, &quality));

    unsigned seen = 0, total = 0;
    // A stream descriptor stays alive until after the next configure call.
    camera3_stream_t streams[2][3]{};
    for (size_t i = 0; i < cfgs.count; i += 4) {
        const auto *p = cfgs.data.i32 + i;
        TEST(p[3] == ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT);
        TEST(p[1] > 0 && p[2] > 0 && p[1] <= int(full.w) && p[2] <= int(full.h));
        for (unsigned j = 0; j < 3; ++j) {
            TEST(times.data.i64[i+j] == p[j] && stalls.data.i64[i+j] == p[j]);
        }
        TEST(times.data.i64[i+3] == frame_ns);
        TEST(p[0] == jpeg_format ? stalls.data.i64[i+3] > 0 : !stalls.data.i64[i+3]);
        if (p[0] != jpeg_format) continue;
        const unsigned w = p[1], h = p[2];
        // Native-resolution sizes are still-only, other sizes have all three formats.
        const unsigned count = w == full.w ? 1 : android ? 3 : 2;
        auto *s = streams[seen & 1];
        camera3_stream_t *ptrs[] = {s,s+1,s+2};
        const int types[] = {jpeg_format, yuv_format, opaque_format};
        for (unsigned n = 0; n < count; ++n) {
            unsigned matches = 0;
            for (size_t j = 0; j < cfgs.count; j += 4) {
                auto *q = cfgs.data.i32 + j;
                matches += q[0] == types[n] && q[1] == int(w) && q[2] == int(h);
            }
            TEST(matches == 1);
            s[n] = {};
            s[n].width = w;
            s[n].height = h;
            s[n].format = types[n];
        }
        if (android) {
            s[0].data_space = HAL_DATASPACE_V0_JFIF;
            s[1].usage = GRALLOC_USAGE_SW_READ_OFTEN;
            s[2].usage = GRALLOC_USAGE_HW_TEXTURE;
        } else {
            s[1].usage = GRALLOC_USAGE_HW_COMPOSER | GRALLOC_USAGE_HW_VIDEO_ENCODER;
        }
        camera3_stream_configuration_t cfg{};
        cfg.streams = ptrs;
        cfg.num_streams = count;
        TEST(!ops->configure_streams(cam, &cfg));
        buffer_handle_t handles[3]{};
        ImportedBuffer imports[3];
        camera3_stream_buffer_t outputs[3]{};
        // AOSP 13 Camera3Device::getJpegBufferSize scales BLOB capacity by
        // area. Chromium 150 uses the full ANDROID_JPEG_MAX_SIZE row.
        static_assert(sizeof(camera3_jpeg_blob_t) == 8);
        constexpr unsigned minimum = 256 * 1024 + sizeof(camera3_jpeg_blob_t);
        const float ratio = float(w * h) / (full.w * full.h);
        unsigned row = android ? unsigned(ratio * (maximum - minimum) + minimum) : maximum;
        for (unsigned n = 0; n < count; ++n) {
            uint32_t stride = 0;
            TEST(!mgr->Allocate(n ? w : row, n ? h : 1, s[n].format, s[n].usage, &handles[n], &stride));
            TEST(imports[n].copy(handles[n]));
            outputs[n] = {s+n, &imports[n].handle, CAMERA3_BUFFER_STATUS_OK, -1, -1};
        }
        const int32_t angle = (seen % 4) * 90;
        constexpr unsigned exif[] = {1,6,3,8};
        TEST(put(settings, ANDROID_JPEG_ORIENTATION, &angle));
        // Chrome requests a matching aspect ratio. Also cover Android's
        // disabled and centre-cropped thumbnails, independently of rotation.
        const bool skip = android && (seen == 2 || seen == 7);
        const bool crop = android && (seen == 3 || seen == 4);
        const bool wide = (w * 9 == h * 16) != crop;
        const int32_t small[] = {skip ? 0 : 160, skip ? 0 : wide ? 90 : 120};
        constexpr uint8_t qualities[] = {75,90,100,45};
        const uint8_t q = qualities[seen % 4];
        TEST(put(settings, ANDROID_JPEG_THUMBNAIL_SIZE, small, 2));
        TEST(put(settings, ANDROID_JPEG_THUMBNAIL_QUALITY, &q));
        camera3_capture_request_t req{};
        req.frame_number = ++num;
        req.settings = settings;
        req.num_output_buffers = requested = count;
        req.output_buffers = outputs;
        bytes = 0;
        TEST(!ops->process_capture_request(cam, &req));
        pthread_mutex_lock(&lock);
        timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_sec += 3;
        int ret = 0;
        while (done != num && !ret) ret = pthread_cond_timedwait(&ready, &lock, &until);
        pthread_mutex_unlock(&lock);
        TEST(!ret && done == num && !failed && bytes > 0);
        TEST(ae_state == ANDROID_CONTROL_AE_STATE_LOCKED && af_mode == ANDROID_CONTROL_AF_MODE_OFF);
        TEST(thumbnail.w == small[0] && thumbnail.h == small[1] && thumbnail.quality == q);
        TEST(jpeg_angle == angle);
        for (unsigned n = 0; n < count; ++n)
            TEST(!inspect(mgr, handles[n], s[n], exif[seen % 4], id));
        TEST(!ops->flush(cam));
        for (unsigned n = 0; n < count; ++n) TEST(!mgr->Free(handles[n]));
        printf("PASS formats client=%d camera=%d size=%ux%u outputs=%u blob=%u jpeg=%d angle=%d\n",
               int(client), id, w, h, count, row, bytes, angle);
        total += count;
        ++seen;
    }
    TEST(seen == 10 && total == (android ? 26u : 18u));
    free_camera_metadata(settings);
    TEST(!hw->close(hw));
    return 0;
}

int hold_failures;

// Mirror the Chrome 150 non-ZSL sequence: wait for modes, issue a single
// trigger, wait for AF/AE/AWB, then apply repeating settings to a new still
// template. A sensor's internal bars have no optical focus peak.
int interaction(camera_module_t *module, cros::cros_camera_hal_t *ext, unsigned &num,
                unsigned id, unsigned w, unsigned h, char *const *devices)
{
    hw_device_t *hw = nullptr;
    TEST(!ext->camera_device_open_ext(&module->common, id ? "1" : "0", &hw,
                                      cros::ClientType::kChrome));
    auto *cam = reinterpret_cast<camera3_device_t *>(hw);
    auto *ops = cam->ops;
    auto *mgr = Manager::GetInstance();
    TEST(mgr && !ops->initialize(cam, &cb));
    const Mode active = readout(id, Readout::full);
    const bool wide = w * 9 == h * 16;
    camera3_stream_t streams[2]{};
    camera3_stream_t *ptrs[] = {streams, streams + 1};
    streams[0].width = w;
    streams[0].height = h;
    streams[0].format = yuv_format;
    streams[0].usage = GRALLOC_USAGE_HW_COMPOSER;
    streams[1].width = active.w;
    streams[1].height = wide ? active.w * 9 / 16 : active.h;
    streams[1].format = jpeg_format;
    streams[1].data_space = HAL_DATASPACE_V0_JFIF;
    camera3_stream_configuration_t cfg{};
    cfg.num_streams = 2;
    cfg.streams = ptrs;
    TEST(!ops->configure_streams(cam, &cfg));
    buffer_handle_t handles[2]{};
    ImportedBuffer imported[2];
    camera3_stream_buffer_t out[2]{};
    for (unsigned i = 0; i < 2; ++i) {
        uint32_t pitch = 0;
        TEST(!mgr->Allocate(i ? jpegCapacity(id) : w, i ? 1 : h, streams[i].format,
                            streams[i].usage, &handles[i], &pitch));
        TEST(imported[i].copy(handles[i]));
        out[i] = {ptrs[i], &imported[i].handle, CAMERA3_BUFFER_STATUS_OK, -1, -1};
    }

    uint8_t mode = id ? ANDROID_CONTROL_AF_MODE_OFF : ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE;
    constexpr uint8_t idle = ANDROID_CONTROL_AF_TRIGGER_IDLE, start = ANDROID_CONTROL_AF_TRIGGER_START;
    constexpr uint8_t cancel = ANDROID_CONTROL_AF_TRIGGER_CANCEL;
    float manual = 0.f;
    uint8_t ae_lock = 0, awb_lock = 0;
    int32_t roi[5]{};
    int32_t bars = ANDROID_SENSOR_TEST_PATTERN_MODE_COLOR_BARS;
    const int32_t small[] = {160, wide ? 90 : 120};
    constexpr uint8_t pre_idle = ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER_IDLE;
    constexpr uint8_t pre_start = ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER_START;
    constexpr uint8_t pre_cancel = ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER_CANCEL;
    auto frame = [&](uint8_t trigger, bool photo = false,
                     uint8_t precapture = ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER_IDLE) -> int {
        int type = photo ? CAMERA3_TEMPLATE_STILL_CAPTURE : CAMERA3_TEMPLATE_PREVIEW;
        auto *tpl = ops->construct_default_request_settings(cam, type);
        TEST(tpl);
        auto *s = clone_camera_metadata(tpl);
        TEST(s && put(s, ANDROID_SENSOR_TEST_PATTERN_MODE, &bars));
        if (photo) TEST(put(s, ANDROID_JPEG_THUMBNAIL_SIZE, small, 2));
        TEST(put(s, ANDROID_CONTROL_AF_MODE, &mode));
        TEST(put(s, ANDROID_CONTROL_AF_TRIGGER, &trigger));
        TEST(put(s, ANDROID_CONTROL_AE_LOCK, &ae_lock));
        TEST(put(s, ANDROID_CONTROL_AWB_LOCK, &awb_lock));
        if (manual) TEST(put(s, ANDROID_LENS_FOCUS_DISTANCE, &manual));
        if (precapture != pre_idle)
            TEST(put(s, ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER, &precapture));
        if (roi[4]) {
            TEST(put(s, ANDROID_CONTROL_AF_REGIONS, roi, 5));
            TEST(put(s, ANDROID_CONTROL_AE_REGIONS, roi, 5));
        }
        camera3_capture_request_t req{};
        req.frame_number = ++num;
        req.settings = s;
        req.output_buffers = out;
        req.num_output_buffers = requested = photo ? 2 : 1;
        bytes = 0;
        TEST(!ops->process_capture_request(cam, &req));
        free_camera_metadata(s);
        pthread_mutex_lock(&lock);
        timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_sec += 3;
        int ret = 0;
        while (done != num && !ret) ret = pthread_cond_timedwait(&ready, &lock, &until);
        pthread_mutex_unlock(&lock);
        TEST(!ret && done == num && !failed);
        TEST(af_mode == mode && af_trigger == trigger);
        TEST(ae_mode == ANDROID_CONTROL_AE_MODE_ON && awb_mode == ANDROID_CONTROL_AWB_MODE_AUTO);
        TEST(ae_trigger == precapture);
        if (!ae_lock && precapture == pre_start)
            TEST(ae_state == ANDROID_CONTROL_AE_STATE_PRECAPTURE);
        if (!ae_lock && precapture == pre_cancel)
            TEST(ae_state == ANDROID_CONTROL_AE_STATE_INACTIVE);
        TEST((bytes > 0) == photo);
        TEST((ae_state == ANDROID_CONTROL_AE_STATE_LOCKED) == bool(ae_lock));
        TEST(awb_result == awb_lock &&
             (awb_state == ANDROID_CONTROL_AWB_STATE_LOCKED) == bool(awb_lock));
        TEST(banding_result == ANDROID_CONTROL_AE_ANTIBANDING_MODE_50HZ);
        if (id) TEST(af_state == ANDROID_CONTROL_AF_STATE_INACTIVE && focus_distance == 0.f);
        if (roi[4]) {
            int32_t mapped[] = {roi[0], roi[1], roi[2], roi[3], 1};
            if (wide) {
                mapped[1] = 306 + roi[1] * 3 / 4;
                mapped[3] = 306 + (roi[3] * 3 + 3) / 4;
            }
            TEST(!memcmp(ae_region, mapped, sizeof(mapped)));
            TEST(!memcmp(af_region, mapped, sizeof(mapped)));
        }
        return 0;
    };
    TEST(!frame(id ? idle : cancel));
    // A genuinely new session must never inherit a previous client's AE
    // lock, manual position, or focus result.
    TEST(exposure >= 9900000 && exposure <= 10100000);
    TEST(focus_distance == 0.f && af_state != ANDROID_CONTROL_AF_STATE_FOCUSED_LOCKED &&
         af_state != ANDROID_CONTROL_AF_STATE_NOT_FOCUSED_LOCKED);
    for (unsigned i = 0; i < 5; ++i) TEST(!frame(idle));
    for (unsigned pass = 0; pass < (id ? 1u : 3u); ++pass) {
        if (pass) {
            // Cancel an active scan and retarget. Then tap again after the
            // first photo without waiting for the four-second AE expiry.
            mode = ANDROID_CONTROL_AF_MODE_AUTO;
            roi[0] = 1482;
            roi[1] = 1075;
            roi[2] = 1780;
            roi[3] = 1373;
            roi[4] = 1;
            if (pass == 1) {
                TEST(!frame(idle) && af_state == ANDROID_CONTROL_AF_STATE_INACTIVE);
                TEST(!frame(start) && af_state == ANDROID_CONTROL_AF_STATE_ACTIVE_SCAN);
                TEST(!frame(idle));
            }
            ae_lock = 0;
            TEST(!frame(cancel) && af_state == ANDROID_CONTROL_AF_STATE_INACTIVE);
            roi[1] = pass == 1 ? 0 : 2175;
            roi[3] = pass == 1 ? 271 : 2447;
            TEST(!frame(idle) && af_state == ANDROID_CONTROL_AF_STATE_INACTIVE);
        }
        uint64_t began = last;
        bool scanning = false, moving = false;
        for (unsigned seq = 0; ; ++seq) {
            TEST(!frame((!id && !seq) ? start : idle, false, !pass && !seq ? pre_start : pre_idle));
            scanning |= af_state == (pass ? ANDROID_CONTROL_AF_STATE_ACTIVE_SCAN :
                                            ANDROID_CONTROL_AF_STATE_PASSIVE_SCAN);
            moving |= lens_state == ANDROID_LENS_STATE_MOVING;
            TEST(last > began && last - began <= 2000000000ULL);
            if ((id || af_state == ANDROID_CONTROL_AF_STATE_NOT_FOCUSED_LOCKED) &&
                ae_state == ANDROID_CONTROL_AE_STATE_CONVERGED &&
                awb_state == ANDROID_CONTROL_AWB_STATE_CONVERGED) break;
        }
        double stable = (last - began) / 1.e6;
        TEST(id || (moving && scanning));
        TEST(lens_state == ANDROID_LENS_STATE_STATIONARY);
        if (pass) ae_lock = 1;
        TEST(!frame(idle));
        float hold = focus_distance;
        int64_t before = exposure;
        int64_t requested_at = now();
        TEST(!frame(idle, true));
        double latency = (now() - requested_at) / 1.e6;
        TEST(latency < 850.);
        TEST(id || af_state == ANDROID_CONTROL_AF_STATE_NOT_FOCUSED_LOCKED);
        TEST(lens_state == ANDROID_LENS_STATE_STATIONARY && focus_distance == hold);
        TEST(std::abs(exposure - before) <= active.line_ns);
        TEST(thumbnail.w == small[0] && thumbnail.h == small[1] && thumbnail.quality == 90);
        TEST(!inspect(mgr, handles[1], streams[1], 1, id));
        TEST(!frame(idle));
        TEST(lens_state == ANDROID_LENS_STATE_STATIONARY && focus_distance == hold);
        TEST(id || af_state == ANDROID_CONTROL_AF_STATE_NOT_FOCUSED_LOCKED);
        TEST(!inspect(mgr, handles[0], streams[0]));
        printf("PASS 3A camera=%u preview=%ux%u pass=%u stable_ms=%.2f jpeg_ms=%.2f "
               "scan=%d move=%d lock=%d\n", id, w, h, pass, stable, latency,
               scanning, moving, int(ae_lock));
    }
    // A Camera2 client can also start metering on an already steady
    // stream and cancel before the next frame. Explicit locks win.
    ae_lock = 0;
    TEST(!frame(idle, false, pre_start));
    TEST(!frame(idle, false, pre_cancel));
    for (int i = 0; i < 30 && ae_state != ANDROID_CONTROL_AE_STATE_CONVERGED; ++i)
        TEST(!frame(idle));
    TEST(ae_state == ANDROID_CONTROL_AE_STATE_CONVERGED);
    TEST(!frame(idle, false, pre_start));
    TEST(!frame(idle) && ae_state == ANDROID_CONTROL_AE_STATE_CONVERGED);
    // Reconfiguration must retain locked 3A settings (camera3.h S4). Idle
    // release and flush are additional power-management paths in this HAL.
    ae_lock = 1;
    TEST(!frame(idle));
    const int64_t held_exposure = exposure;
    const int held_af = af_state, held_iso = iso;
    const float held_focus = focus_distance;
    for (uint8_t pre : {pre_start, pre_cancel}) {
        TEST(!frame(idle, false, pre) && ae_state == ANDROID_CONTROL_AE_STATE_LOCKED);
        TEST(exposure == held_exposure && iso == held_iso);
    }
    printf("PASS precapture camera=%u preview=%ux%u start, cancel, convergence and lock\n", id, w, h);
    auto held = [&](const char *step, int af, float position) -> int {
        TEST(!frame(idle));
        bool good = af_state == af && focus_distance == position &&
                    lens_state == ANDROID_LENS_STATE_STATIONARY &&
                    std::abs(exposure - held_exposure) <= active.line_ns && iso == held_iso &&
                    awb_state == ANDROID_CONTROL_AWB_STATE_CONVERGED;
        printf("%s hold camera=%u preview=%ux%u step=%s af=%d/%d focus=%.2f/%.2f "
               "exposure_ns=%" PRId64 "/%" PRId64 " iso=%d/%d moving=%d\n",
               good ? "PASS" : "FAIL", id, w, h, step, af_state, af, focus_distance, position,
               exposure, held_exposure, iso, held_iso, lens_state);
        if (!good) ++hold_failures;
        return 0;
    };
    if (!id) {
        // A new region by itself is neither AF_TRIGGER_START nor CANCEL.
        roi[1] = 0;
        roi[3] = 271;
        TEST(!held("region", held_af, held_focus));
        roi[1] = 2175;
        roi[3] = 2447;
        TEST(!frame(start));
        for (unsigned n = 0; af_state == ANDROID_CONTROL_AF_STATE_ACTIVE_SCAN && n < 60; ++n)
            TEST(!frame(idle));
        TEST(af_state == held_af);
    }
    cfg.num_streams = 1;
    TEST(!ops->configure_streams(cam, &cfg));
    TEST(!held("configure", held_af, held_focus));
    TEST(!ops->flush(cam));
    TEST(!held("flush", held_af, held_focus));
    // HAL closes the stream after 500 ms. IMX355 then has a separate
    // 1000 ms runtime PM delay with up to 25% timer slack. GC5035 and the
    // lens have no such delay. Verify both active and suspended states.
    // Resolve the adapter numbers outside the jail before starting this
    // test. Only accept numeric prefixes and the board's three chip addresses.
    char power[3][80];
    constexpr const char *suffix[] = {"-001a", "-0037", "-000c"};
    for (unsigned i = 0; i < 3; ++i) {
        const size_t n = strspn(devices[i], "0123456789");
        TEST(n > 0 && n <= 10 && !strcmp(devices[i] + n, suffix[i]));
        snprintf(power[i], sizeof(power[i]), "/sys/bus/i2c/devices/%s/power/runtime_status", devices[i]);
    }
    int idle_ms[] = {-1, -1, -1};
    int64_t since = now();
    for (unsigned round = 0; ; ++round) {
        bool all_idle = true;
        for (unsigned i = 0; i < 3; ++i) {
            auto *file = fopen(power[i], "r");
            char state[32]{};
            TEST(file && fgets(state, sizeof(state), file));
            fclose(file);
            int elapsed = (now() - since) / 1000000;
            if (!round && (i == id || (i == 2 && !id))) TEST(!strcmp(state, "active\n"));
            if (!strcmp(state, "suspended\n")) {
                if (idle_ms[i] < 0) idle_ms[i] = elapsed;
            } else {
                TEST(idle_ms[i] < 0);
                all_idle = false;
            }
            if (idle_ms[i] < 0 && elapsed >= (i ? 850 : 2200)) {
                printf("idle timeout %s elapsed_ms=%d state=%s", power[i], elapsed, state);
                return 1;
            }
        }
        if (all_idle) break;
        usleep(25000);
    }
    printf("3A idle camera=%u preview=%ux%u rear_ms=%d front_ms=%d lens_ms=%d\n",
           id, w, h, idle_ms[0], idle_ms[1], idle_ms[2]);
    TEST(idle_ms[0] <= 2200 && idle_ms[1] <= 850 && idle_ms[2] <= 850);
    printf("PASS 3A fresh session and idle power camera=%u preview=%ux%u\n", id, w, h);
    TEST(!held("idle", held_af, held_focus));
    if (!id) {
        mode = ANDROID_CONTROL_AF_MODE_OFF;
        manual = maxFocus;
        for (int i = 0; i < 8; ++i) TEST(!frame(idle));
        TEST(focus_distance == maxFocus && lens_state == ANDROID_LENS_STATE_STATIONARY);
        TEST(!ops->flush(cam));
        TEST(!held("manual", ANDROID_CONTROL_AF_STATE_INACTIVE, maxFocus));

        // Stay well inside the first bright IMX355 bar, away from every
        // edge. An explicit tap must search even when the first image has
        // no detail. The electronic pattern has no optical peak, so the
        // sweep must fail and restore the previous near position.
        mode = ANDROID_CONTROL_AF_MODE_AUTO;
        manual = 0.f;
        roi[0] = 40;
        roi[1] = 1024;
        roi[2] = 220;
        roi[3] = 1280;
        roi[4] = 1;
        TEST(!frame(idle) && af_state == ANDROID_CONTROL_AF_STATE_INACTIVE);
        TEST(focus_distance == maxFocus && lens_state == ANDROID_LENS_STATE_STATIONARY);
        uint64_t start_time = last;
        unsigned scan_frames = 0;
        bool moving = false, far = false, mid = false, near = false;
        while (true) {
            TEST(!frame(scan_frames ? idle : start));
            TEST(last > start_time && last - start_time <= 2000000000ULL);
            TEST(std::abs(exposure - held_exposure) <= active.line_ns && iso == held_iso);
            TEST(focus_distance >= 0 && focus_distance <= maxFocus);
            if (af_state == ANDROID_CONTROL_AF_STATE_NOT_FOCUSED_LOCKED) break;
            TEST(af_state == ANDROID_CONTROL_AF_STATE_ACTIVE_SCAN);
            ++scan_frames;
            moving |= lens_state == ANDROID_LENS_STATE_MOVING;
            far |= focus_distance == 0.f;
            mid |= far && focus_distance > 3.f && focus_distance < 7.f;
            near |= mid && focus_distance == maxFocus;
        }
        TEST(moving && far && mid && near && scan_frames >= 7);
        TEST(focus_distance == maxFocus && lens_state == ANDROID_LENS_STATE_STATIONARY);
        const double duration = (last - start_time) / 1.e6;
        TEST(!frame(idle) && af_state == ANDROID_CONTROL_AF_STATE_NOT_FOCUSED_LOCKED);
        TEST(focus_distance == maxFocus && lens_state == ANDROID_LENS_STATE_STATIONARY);
        printf("PASS flat AF preview=%ux%u frames=%u ms=%.2f far=%d mid=%d near=%d "
               "moving=%d af=%d focus=%.2f exposure_ns=%" PRId64 " iso=%d\n",
               w, h, scan_frames, duration, far, mid, near, moving, af_state, focus_distance,
               exposure, iso);
    }
    awb_lock = 1;
    TEST(!frame(idle));
    TEST(!ops->flush(cam));
    TEST(!ops->configure_streams(cam, &cfg));
    TEST(!frame(idle));
    TEST(std::abs(exposure - held_exposure) <= active.line_ns && iso == held_iso);
    awb_lock = 0;
    TEST(!frame(idle));
    TEST(awb_state == ANDROID_CONTROL_AWB_STATE_CONVERGED);
    printf("PASS AWB camera=%u preview=%ux%u lock, flush, configure, unlock with AE held\n", id, w, h);
    TEST(!ops->flush(cam));
    for (auto handle : handles) TEST(!mgr->Free(handle));
    TEST(!hw->close(hw));
    return 0;
}
} // namespace

int main(int argc, char **argv)
{
    setvbuf(stdout, nullptr, _IOLBF, 0);
    bool video = argc == 3 && !strcmp(argv[2],"--video");
    bool all_formats = argc == 3 && !strcmp(argv[2],"--formats");
    bool controls = argc == 6 && !strcmp(argv[2],"--controls");
    TEST(argc == 2 || video || all_formats || controls);
    TEST(cameraSandbox());
    auto *lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!lib) printf("dlopen: %s\n", dlerror());
    TEST(lib);
    auto *ext = static_cast<cros::cros_camera_hal_t *>(dlsym(lib, CROS_CAMERA_HAL_INFO_SYM_AS_STR));
    TEST(ext && ext->set_up && ext->tear_down && !ext->set_privacy_switch_state);
    ext->set_up(nullptr);
    auto *module = static_cast<camera_module_t *>(dlsym(lib, "HMI"));
    TEST(module && module->init && !module->init() && module->get_number_of_cameras() == 2);
    camera_module_callbacks_t callbacks{};
    TEST(!module->set_callbacks(&callbacks));
    unsigned num = 0;
    if (controls) {
        TEST(ext->camera_device_open_ext);
        for (unsigned id : {0u, 1u}) {
            TEST(!interaction(module, ext, num, id, 1280, 960, argv + 3));
            TEST(!interaction(module, ext, num, id, 1280, 720, argv + 3));
            TEST(!interaction(module, ext, num, id, 1920, 1080, argv + 3));
        }
        ext->tear_down();
        printf("3A hold failures=%d\n", hold_failures);
        TEST(!hold_failures);
        puts("PASS Chrome 3A sequence, rapid retarget, AE lock, JPEG and preview resume");
        return 0;
    }
    if (all_formats) {
        for (int id : {0,1}) {
            TEST(!formats(module,ext,num,id,cros::ClientType::kChrome));
            TEST(!formats(module,ext,num,id,cros::ClientType::kAndroid));
        }
        ext->tear_down();
        puts("PASS all advertised Camera3 formats, imported buffers and four JPEG orientations");
        return 0;
    }
    for (int i = 0; i < (video ? 2 : 3); ++i) {
        int id = i % 2;
        camera_info_t info{};
        TEST(!module->get_camera_info(id, &info));
        TEST(info.facing == (id ? CAMERA_FACING_FRONT : CAMERA_FACING_BACK));
        TEST(info.orientation == 0);
        TEST(info.conflicting_devices_length == 1);
        TEST(info.static_camera_characteristics &&
             !validate_camera_metadata_structure(info.static_camera_characteristics, nullptr));
        camera_metadata_ro_entry_t e{};
        TEST(!find_camera_metadata_ro_entry(info.static_camera_characteristics,
                                            ANDROID_SENSOR_ORIENTATION, &e));
        TEST(e.type == TYPE_INT32 && e.count == 1 && e.data.i32[0] == info.orientation);
        TEST(!find_camera_metadata_ro_entry(info.static_camera_characteristics,
                                            ANDROID_CONTROL_MAX_REGIONS, &e));
        TEST(e.count == 3 && e.data.i32[0] == 1 && e.data.i32[2] == (id ? 0 : 1));
        TEST(getByte(info.static_camera_characteristics, ANDROID_CONTROL_AE_LOCK_AVAILABLE) == 1);
        TEST(getByte(info.static_camera_characteristics, ANDROID_CONTROL_AWB_LOCK_AVAILABLE) == 1);
        TEST(!find_camera_metadata_ro_entry(info.static_camera_characteristics,
                                            ANDROID_CONTROL_AE_AVAILABLE_ANTIBANDING_MODES, &e));
        TEST(e.type == TYPE_BYTE && e.count == 3 && e.data.u8[0] == 0 &&
             e.data.u8[1] == 1 && e.data.u8[2] == 2);
        printf("open id=%d tags=%zu rotation=%d\n", id,
               get_camera_metadata_entry_count(info.static_camera_characteristics), info.orientation);
        hw_device_t *hw = nullptr, *second = nullptr;
        auto open = module->common.methods->open;
        TEST(!open(&module->common, id ? "1" : "0", &hw));
        TEST(open(&module->common, id ? "0" : "1", &second) == -EBUSY);
        auto *cam = reinterpret_cast<camera3_device_t *>(hw);
        TEST(!cam->ops->initialize(cam,&cb));
        for (int type = CAMERA3_TEMPLATE_PREVIEW; type <= CAMERA3_TEMPLATE_VIDEO_SNAPSHOT; ++type) {
            auto *tpl = cam->ops->construct_default_request_settings(cam, type);
            TEST(tpl && getByte(tpl, ANDROID_CONTROL_AE_ANTIBANDING_MODE) ==
                        ANDROID_CONTROL_AE_ANTIBANDING_MODE_50HZ);
            TEST(getByte(tpl, ANDROID_CONTROL_AWB_LOCK) == ANDROID_CONTROL_AWB_LOCK_OFF);
        }
        printf("PASS templates camera=%d count=4 banding=50 AWB=0\n", id);
        if (video) {
            TEST(!stills(cam,num,id,info.static_camera_characteristics,true,true));
            TEST(!hw->close(hw));
            continue;
        }
        TEST(!preview(cam,num,i < 2,!id));
        if (i < 2) TEST(!preview(cam,num,false,!id));
        if (i < 2) {
            // This group locks the 10 ms power-on exposure immediately.
            // Start a new open session after the unlocked preview tests.
            TEST(!hw->close(hw));
            TEST(!open(&module->common, id ? "1" : "0", &hw));
            cam = reinterpret_cast<camera3_device_t *>(hw);
            TEST(!cam->ops->initialize(cam, &cb));
            TEST(!stills(cam,num,id,info.static_camera_characteristics,false));
            TEST(!stills(cam,num,id,info.static_camera_characteristics,true));
        }
        TEST(!hw->close(hw));
    }
    if (!video) {
        TEST(ext->camera_device_open_ext);
        using Client = cros::ClientType;
        for (auto client : {Client::kChrome, Client::kAndroid, Client::kAshChrome,
                            Client::kUnknown, Client::kLacrosChrome})
            TEST(!tap(module, ext, num, client, false));
        TEST(!tap(module, ext, num, Client::kChrome, true));
        puts("PASS Chrome 16:9 AE/AF, 4:3, mixed streams, Android and Camera3 coordinates");
    }
    ext->tear_down();
    if (video) {
        puts("PASS Camera3 dual 1080p and 720p, interleaving and video snapshots");
        return 0;
    }
    puts("PASS CCHI and software privacy switch fallback");
    puts("PASS Camera3 switch, preview, JPEG, reconfigure, flush, close");
    return 0;
}
