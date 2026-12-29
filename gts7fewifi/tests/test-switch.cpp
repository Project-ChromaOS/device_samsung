// SPDX-License-Identifier: GPL-2.0-only
// Exercise a long-lived Camera3 client with no user session or scene data.
#include "metadata.h"
#include "camera-sandbox.h"
#include "imported-buffer.h"
#include <cros-camera/cros_camera_hal.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <time.h>

using namespace t733;
using Manager = cros::CameraBufferManager;

namespace {
#define CHECK(expr) do { if (!(expr)) { \
    printf("test-switch failure line %d: %s\n", __LINE__, #expr); return false; } } while (0)

pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t event = PTHREAD_COND_INITIALIZER;
unsigned done;
uint64_t timestamp;
bool failed;

void notify(const camera3_callback_ops *, const camera3_notify_msg_t *msg)
{
    pthread_mutex_lock(&lock);
    if (msg->type != CAMERA3_MSG_SHUTTER || msg->message.shutter.frame_number != done + 1 ||
        msg->message.shutter.timestamp <= timestamp)
        failed = true;
    else
        timestamp = msg->message.shutter.timestamp;
    pthread_mutex_unlock(&lock);
}

void finish(const camera3_callback_ops *, const camera3_capture_result_t *r)
{
    pthread_mutex_lock(&lock);
    camera_metadata_ro_entry_t value{};
    if (!r->result || r->frame_number != done + 1 || r->partial_result != 1 ||
        r->num_output_buffers != 1 || !r->output_buffers ||
        r->output_buffers[0].status != CAMERA3_BUFFER_STATUS_OK ||
        r->output_buffers[0].acquire_fence != -1 || r->output_buffers[0].release_fence != -1 ||
        validate_camera_metadata_structure(r->result, nullptr) ||
        find_camera_metadata_ro_entry(r->result, ANDROID_SENSOR_TIMESTAMP, &value) ||
        value.count != 1 || value.type != TYPE_INT64 || value.data.i64[0] != int64_t(timestamp) ||
        find_camera_metadata_ro_entry(r->result, ANDROID_SENSOR_TEST_PATTERN_MODE, &value) ||
        value.count != 1 || value.type != TYPE_INT32 ||
        value.data.i32[0] != ANDROID_SENSOR_TEST_PATTERN_MODE_COLOR_BARS)
        failed = true;
    ++done;
    pthread_cond_broadcast(&event);
    pthread_mutex_unlock(&lock);
}

const camera3_callback_ops_t cb{finish, notify};

bool set(camera_metadata_t *settings, unsigned key, const void *data)
{
    camera_metadata_entry_t entry{};
    return settings && !find_camera_metadata_entry(settings, key, &entry) &&
           !update_camera_metadata_entry(settings, entry.index, data, 1, nullptr);
}

bool stats(int &fds, int &threads, int &rss)
{
    FILE *file = fopen("/proc/self/status", "r");
    CHECK(file);
    char line[256];
    threads = rss = 0;
    while (fgets(line, sizeof(line), file)) {
        if (!strncmp(line, "Threads:", 8)) CHECK(sscanf(line+8, "%d", &threads) == 1);
        if (!strncmp(line, "VmRSS:", 6)) CHECK(sscanf(line+6, "%d", &rss) == 1);
    }
    CHECK(!fclose(file) && threads > 0 && rss > 0);
    // Exclude our own directory handle, "." and "..".
    DIR *dir = opendir("/proc/self/fd");
    CHECK(dir);
    fds = -1;
    errno = 0;
    while (auto *entry = readdir(dir))
        if (entry->d_name[0] != '.') ++fds;
    CHECK(!errno && !closedir(dir) && fds > 0);
    return true;
}


int64_t now_ns()
{
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

bool stream(camera3_device_t *cam, camera3_stream_t *s, unsigned &num)
{
    auto *mgr = Manager::GetInstance();
    auto *ops = cam->ops;
    camera3_stream_configuration_t cfg{};
    cfg.num_streams = 1;
    cfg.streams = &s;
    CHECK(mgr && !ops->configure_streams(cam, &cfg));
    const auto *tpl = ops->construct_default_request_settings(cam, CAMERA3_TEMPLATE_PREVIEW);
    CHECK(tpl);
    camera_metadata_t *settings = clone_camera_metadata(tpl);
    const int32_t bars = ANDROID_SENSOR_TEST_PATTERN_MODE_COLOR_BARS;
    const uint8_t off = ANDROID_CONTROL_AF_MODE_OFF;
    CHECK(set(settings, ANDROID_SENSOR_TEST_PATTERN_MODE, &bars));
    CHECK(set(settings, ANDROID_CONTROL_AF_MODE, &off));
    buffer_handle_t handle{};
    uint32_t pitch = 0;
    CHECK(!mgr->Allocate(s->width, s->height, s->format, s->usage, &handle, &pitch));
    ImportedBuffer copy;
    CHECK(copy.copy(handle));
    for (int frame = 0; frame < 4; ++frame) {
        // A rejected configuration should leave the previous outputs usable.
        if (frame == 2) {
            camera3_stream_t invalid = *s;
            invalid.width = 800;
            invalid.height = 800;
            invalid.priv = nullptr;
            camera3_stream_t *other = &invalid;
            camera3_stream_configuration_t bad{};
            bad.num_streams = 1;
            bad.streams = &other;
            CHECK(ops->configure_streams(cam, &bad) == -EINVAL);
        }
        camera3_stream_buffer_t out{s, &copy.handle, CAMERA3_BUFFER_STATUS_OK, -1, -1};
        camera3_capture_request_t req{};
        req.frame_number = ++num;
        // Explicitly supply bars on every request, even after an error.
        req.settings = settings;
        req.output_buffers = &out;
        req.num_output_buffers = 1;
        CHECK(!ops->process_capture_request(cam, &req));
        pthread_mutex_lock(&lock);
        timespec until{};
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_sec += 3;
        int rc = 0;
        while (done != num && !rc) rc = pthread_cond_timedwait(&event, &lock, &until);
        bool ok = !rc && !failed && done == num;
        pthread_mutex_unlock(&lock);
        CHECK(ok);
        android_ycbcr layout{};
        CHECK(!mgr->LockYCbCr(handle, 0, 0, 0, s->width, s->height, &layout));
        CHECK(layout.y && layout.ystride >= s->width);
        // The two sensors generate different patterns. Check every visible
        // luma sample without assuming the bars run in a specific direction.
        auto *y = static_cast<const uint8_t *>(layout.y);
        unsigned lo = 255, hi = 0, mid_lo = 255, mid_hi = 0;
        uint64_t sum = 0;
        for (unsigned row = 0; row < s->height; ++row) {
            const auto *line = y + row * layout.ystride;
            unsigned low = 255, high = 0;
            for (unsigned x = 0; x < s->width; ++x) {
                if (line[x] < low) low = line[x];
                if (line[x] > high) high = line[x];
                sum += line[x];
            }
            if (row == s->height / 2) {
                mid_lo = low;
                mid_hi = high;
            }
            if (low < lo) lo = low;
            if (high > hi) hi = high;
        }
        CHECK(!mgr->Unlock(handle));
        if (num <= 16 || lo < 16 || hi > 235 || hi - lo < 150)
            printf("switch luma frame=%u size=%ux%u range=%u..%u mean=%" PRIu64 " center=%u..%u\n",
                   num, s->width, s->height, lo, hi, sum / (s->width * s->height), mid_lo, mid_hi);
        CHECK(lo >= 16 && hi <= 235 && hi - lo >= 150);
    }
    CHECK(!ops->flush(cam));
    free_camera_metadata(settings);
    CHECK(!mgr->Free(handle));
    return true;
}

bool run(const char *filename)
{
    CHECK(cameraSandbox());
    auto *lib = dlopen(filename, RTLD_NOW | RTLD_LOCAL);
    CHECK(lib);
    auto *ext = static_cast<cros::cros_camera_hal_t *>(dlsym(lib, CROS_CAMERA_HAL_INFO_SYM_AS_STR));
    CHECK(ext && ext->set_up && ext->tear_down && ext->camera_device_open_ext);
    ext->set_up(nullptr);
    auto *module = static_cast<camera_module_t *>(dlsym(lib, "HMI"));
    CHECK(module && module->init && !module->init() && module->get_number_of_cameras() == 2);
    camera_module_callbacks_t callbacks{};
    CHECK(!module->set_callbacks(&callbacks));
    unsigned num = 0;
    int base_fds = 0, base_threads = 0, base_rss = 0;
    for (int n = 0; n < 48; ++n) {
        const bool front = n % 2;
        auto type = n % 4 < 2 ? cros::ClientType::kChrome : cros::ClientType::kAndroid;
        hw_device_t *hw = nullptr, *other = nullptr;
        int64_t start = now_ns();
        CHECK(!ext->camera_device_open_ext(&module->common, front ? "1" : "0", &hw, type));
        CHECK(hw && module->common.methods->open(&module->common, front ? "0" : "1", &other) == -EBUSY);
        auto *cam = reinterpret_cast<camera3_device_t *>(hw);
        CHECK(!cam->ops->initialize(cam, &cb));
        camera3_stream_t streams[2]{};
        for (int i = 0; i < 2; ++i) {
            auto &s = streams[i];
            bool full = (i == 0) == (n % 8 < 4);
            s.width = full ? 1920 : 1280;
            s.height = full ? 1080 : 720;
            s.format = yuv_format;
            s.usage = GRALLOC_USAGE_SW_READ_OFTEN;
            CHECK(stream(cam, &s, num));
        }
        CHECK(!hw->close(hw));
        // Let the joined camera task leave the process task list.
        usleep(50000);
        int fds, threads, rss;
        CHECK(stats(fds, threads, rss));
        printf("switch open=%d sensor=%d client=%d frames=%u first=%u fds=%d threads=%d rss_kib=%d ms=%.2f\n",
               n + 1, int(front), int(type), num, streams[0].height, fds, threads, rss,
               (now_ns() - start) / 1.e6);
        // Warm up both client types, stream orders and sensors before comparing.
        if (n == 7) {
            base_fds = fds;
            base_threads = threads;
            base_rss = rss;
        } else if (n > 7) {
            CHECK(fds == base_fds && threads == base_threads && rss <= base_rss + 16384);
        }
    }
    ext->tear_down();
    CHECK(num == 384);
    puts("PASS switch 48 opens, 96 configurations and rejected changes, 384 checked frames");
    return true;
}
} // namespace

int main(int argc, char **argv)
{
    setvbuf(stdout, nullptr, _IOLBF, 0);
    return argc == 2 && run(argv[1]) ? 0 : 1;
}
