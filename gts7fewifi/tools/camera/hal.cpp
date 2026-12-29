// SPDX-License-Identifier: GPL-2.0-only
// Camera HAL for the two fixed SM-T733 sensors sharing CSID0 / VFE0.
// Requests are serialized by one worker. Only a request may start streaming.
#include "metadata.h"
#include "isp.h"
#include <cros-camera/cros_camera_hal.h>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <pthread.h>
#include <time.h>
#include <unistd.h>

namespace t733 {
bool fill(Isp &, camera3_stream_buffer_t &, Settings, Shot, int *);
namespace {
struct Request {
    uint32_t frame;
    int64_t submitted;
    Settings settings;
    unsigned count;
    camera3_stream_buffer_t outputs[max_outputs];
    buffer_handle_t handles[max_outputs];
};

struct Lock {
    pthread_mutex_t *mutex;
    explicit Lock(pthread_mutex_t *m) : mutex(m) { pthread_mutex_lock(mutex); }
    ~Lock() { pthread_mutex_unlock(mutex); }
    Lock(const Lock &) = delete;
    Lock &operator=(const Lock &) = delete;
};

// max_buffers is per stream. A second stream can submit its first buffer
// when four buffers on the first stream are already outstanding. Reserve
// space for returning these late requests during flush, without increasing
// the normal capture pipeline depth.
constexpr unsigned queue_capacity = max_requests * max_outputs;

// The camera has one worker. A synchronous preview client cannot return
// its buffers until that worker finishes filling them. Preserve just the
// next exposure if a slow result is followed by immediate resubmission.
struct PreviewTiming {
    int64_t ready = 0;
    uint32_t sequence = 0;

    bool accept(const RawFrame &raw, int64_t submitted) const
    {
        const int64_t age = submitted - raw.timestamp;
        if (age < 2 * frame_ns) return true;
        // Limit the extra frame to a quarter-period handoff. Requests
        // already in flight, a client pause or a sequence gap keep the
        // original freshness rule. Sensor timestamps are never adjusted.
        return age < 3 * frame_ns && ready && submitted >= ready &&
               submitted - ready < frame_ns / 4 && raw.sequence == sequence + 1;
    }
};

struct Device {
    camera3_device_t camera{};
    int id = -1;
    const camera3_callback_ops_t *client = nullptr;
    camera_metadata_t *templates[CAMERA3_TEMPLATE_COUNT]{};
    pthread_t thread{};
    pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t event = PTHREAD_COND_INITIALIZER;
    camera3_stream_t *streams[max_outputs]{};
    unsigned num_streams = 0;
    Readout streaming_mode = Readout::binned;
    bool chrome = false, wide_preview = false;
    Settings latest{};
    Request queue[queue_capacity]{};
    std::atomic<unsigned> submitting{0};
    unsigned head = 0, pending = 0;
    bool got_settings = false, processing = false, flushing = false, exiting = false;
    Capture sensor;
    CaptureState saved{};
    Isp isp;
    Autofocus autofocus;
    bool bars = false, focusFault = false;
    Precapture precapture;
    PreviewTiming timing;
    Params params{};

    void loop();
    void process(Request &req, bool cancel);
    void error(uint32_t frame, int code, camera3_stream_t *stream = nullptr);
    bool accepts(camera3_stream_t *stream) const;
    void suspend();
    void stop();
};

Device dev;
pthread_mutex_t module_lock = PTHREAD_MUTEX_INITIALIZER;
camera_metadata_t *info[2]{};
unsigned sensor_ids[2]{}, count = 0;
bool initialized = false, rear_lens = false;
char device0[] = "0", device1[] = "1";
char *conflicts[] = {device1, device0};

void Device::error(uint32_t frame, int code, camera3_stream_t *stream)
{
    camera3_notify_msg_t msg{};
    msg.type = CAMERA3_MSG_ERROR;
    msg.message.error = {frame, stream, code};
    client->notify(client, &msg);
}

void Device::suspend()
{
    // Camera3 keeps 3A state across stream configuration (camera3.h S4).
    // Retain controls only within this open session. Release VFE, lens,
    // DMA mappings and all private image storage even when an AE/AF lock
    // is held. A flush followed by configure must not save twice.
    if (sensor.sensorId() >= 0) saved = sensor.state();
    timing = {};
    sensor.stop();
    isp.clear();
}

void Device::stop()
{
    // Close, stream errors and test-pattern changes start a new 3A state.
    suspend();
    saved = {};
    params = {};
    autofocus.reset(0, 0);
    precapture = {};
    bars = focusFault = false;
}

void Device::process(Request &req, bool cancel)
{
    int ret = cancel ? -ECANCELED : 0;
    Readout type = streaming_mode;
    bool preview = req.settings.intent == ANDROID_CONTROL_CAPTURE_INTENT_PREVIEW ||
                   req.settings.intent == ANDROID_CONTROL_CAPTURE_INTENT_VIDEO_RECORD;
    bool wide = true;
    for (unsigned i = 0; i < req.count; ++i) {
        auto &stream = *req.outputs[i].stream;
        if (stream.width > 1280) type = Readout::full;
        preview &= stream.format != jpeg_format;
        wide &= stream.width * 9 == stream.height * 16;
    }
    if (!ret && (sensor.sensorId() >= 0 || saved.valid()) && bars != req.settings.bars) stop();
    const Mode next = readout(id, type);
    if (!preview || sensor.sensorId() < 0 || sensor.format() != next) timing = {};
    if (!ret && (sensor.sensorId() < 0 || sensor.format() != next)) {
        if (sensor.sensorId() < 0 && !saved.valid()) isp.reset(id);
        size_t largest = 0;
        for (unsigned i = 0; i < num_streams; ++i) {
            const auto &s = *streams[i];
            if (s.width > next.w || s.height > next.h) continue;
            // A full-resolution 4:3 JPEG uses the demosaiced image directly.
            if (s.width == next.w && s.height == next.h) continue;
            size_t pixels = size_t(s.width) * s.height;
            if (pixels > largest) largest = pixels;
        }
        if (!isp.prepare(next, largest)) ret = -ENOMEM;
    }
    if (!ret && sensor.sensorId() < 0) {
        bars = req.settings.bars;
        ret = sensor.start(id, bars, type, saved, streaming_mode == Readout::full);
        if (!saved.valid() || !sensor.hasLens() ||
            saved.far != sensor.farLimit() || saved.near != sensor.nearLimit() ||
            saved.focus != sensor.focusPosition())
            autofocus.reset(sensor.farLimit(), sensor.nearLimit());
        focusFault |= req.settings.lens && !sensor.hasLens();
        saved = {};
    } else if (!ret) {
        ret = sensor.switchMode(type);
    }
    RawFrame raw{};
    if (!ret) {
        // Only discard frames already stale when the request was submitted.
        // Waiting behind an earlier request does not make a frame stale.
        // At most one ring can predate a pause in client submissions.
        const unsigned buffer_count = sensor.bufferCount();
        for (unsigned i = 0; i <= buffer_count; ++i) {
            ret = sensor.read(&raw);
            if (ret || timing.accept(raw, req.submitted) || i == buffer_count) break;
            ret = sensor.release(raw);
            if (ret) break;
        }
    }
    timing = {};
    camera3_capture_result_t result{};
    result.frame_number = req.frame;
    result.num_output_buffers = req.count;
    result.output_buffers = req.outputs;
    if (ret) {
        if (!cancel) {
            fprintf(stderr, "T733 camera %d capture failed (%d)\n", id, ret);
            stop();
        }
        error(req.frame, CAMERA3_MSG_ERROR_REQUEST);
        for (unsigned i = 0; i < req.count; ++i) {
            auto &out = req.outputs[i];
            out.status = CAMERA3_BUFFER_STATUS_ERROR;
            out.release_fence = out.acquire_fence;
            out.acquire_fence = -1;
        }
        client->process_capture_result(client, &result);
        return;
    }

    camera3_notify_msg_t msg{};
    msg.type = CAMERA3_MSG_SHUTTER;
    msg.message.shutter.frame_number = req.frame;
    msg.message.shutter.timestamp = raw.timestamp;
    client->notify(client, &msg);

    raw = raw.active();
    const Mode active = readout(id, Readout::full), mode = sensor.format();
    // Modify only this worker's request. The saved repeating controls stay
    // in the client's coordinate system. A still request may omit preview.
    if (chrome && wide_preview) {
        auto &ae = req.settings.metering;
        auto &af = req.settings.focus.region;
        ae = ae.fromWidePreview(active);
        af = af.fromWidePreview(active);
    }
    params = isp.measure(raw, sensor.exposure, sensor.gain, sensor.max_exposure,
                         req.settings.ae_lock, req.settings.metering.project(active, raw),
                         req.settings.banding, req.settings.awb_lock);
    Result state{raw.timestamp, int64_t(sensor.exposure) * mode.line_ns,
                 Isp::iso(id, sensor.gain, params.boost), 0, params.balanced};
    state.frame_duration = int64_t(mode.line_ns) * mode.frame_lines;
    bool changed = sensor.exposure != params.exposure || sensor.gain != params.gain;
    int control_error = sensor.setExposure(params.exposure, params.gain);
    if (!control_error && changed) isp.exposureWritten(monotonic_ns(), mode);
    bool exposed = !control_error && params.settled;
    state.ae_state = precapture.update(req.settings, exposed);
    if (req.settings.lens) {
        auto &af = req.settings.focus;
        if (!focusFault) {
            Contrast c = Autofocus::measure(raw, af.region.project(active, raw));
            state.focus = autofocus.update(af, sensor.focusPosition(), c,
                                           exposed, raw.timestamp);
            if (state.focus.target != sensor.focusPosition()) {
                if (sensor.setFocus(state.focus.target)) {
                    // No more moves this session. Keep preview and capture
                    // working and finish any pending AF trigger as failed.
                    focusFault = true;
                    fprintf(stderr, "T733 lens move failed, stopping AF\n");
                } else {
                    autofocus.moved(monotonic_ns());
                }
            }
        }
        if (focusFault) {
            state.focus.moving = false;
            state.focus.state = af.mode == FocusMode::off ? FocusState::inactive : FocusState::failed;
        }
    }
    bool rendered = isp.render(wide ? raw.wide() : raw);
    ret = sensor.release(raw);
    for (unsigned i = 0; i < req.count; ++i) {
        auto &out = req.outputs[i];
        if (!rendered) {
            out.release_fence = out.acquire_fence;
            out.acquire_fence = -1;
        }
        Shot shot{unsigned(id), state.exposure_ns, state.iso};
        if (!rendered || !fill(isp, out, req.settings, shot, &state.jpeg_bytes)) {
            preview = false;
            out.status = CAMERA3_BUFFER_STATUS_ERROR;
            error(req.frame, CAMERA3_MSG_ERROR_BUFFER, out.stream);
        }
    }
    auto *meta = metadata(id, req.settings, &state);
    if (meta) {
        result.result = meta;
        result.partial_result = 1;
        if (preview && !ret && !control_error)
            timing = {monotonic_ns(), raw.sequence};
    } else {
        error(req.frame, CAMERA3_MSG_ERROR_RESULT);
    }
    client->process_capture_result(client, &result);
    if (meta) free_camera_metadata(meta);
    if (ret || control_error || !rendered) stop();
}

void Device::loop()
{
    Lock guard(&mutex);
    while (!exiting || pending) {
        if (!pending) {
            if (sensor.sensorId() >= 0) {
                int64_t end = monotonic_ns() + 500000000;
                timespec ts{end / 1000000000, end % 1000000000};
                if (pthread_cond_clockwait(&event, &mutex, CLOCK_MONOTONIC, &ts) == ETIMEDOUT &&
                    !pending) suspend();
            } else {
                pthread_cond_wait(&event, &mutex);
            }
            continue;
        }
        Request req = queue[head];
        // Camera3 grants ownership of the handles for this request only.
        // The framework's array of buffer pointers can already be gone.
        for (unsigned i = 0; i < req.count; ++i) req.outputs[i].buffer = &req.handles[i];
        queue[head] = {};
        head = (head + 1) % queue_capacity;
        --pending;
        processing = true;
        bool cancel = flushing || exiting;
        pthread_mutex_unlock(&mutex);
        process(req, cancel);
        pthread_mutex_lock(&mutex);
        processing = false;
        pthread_cond_broadcast(&event);
    }
    stop();
}

bool Device::accepts(camera3_stream_t *stream) const
{
    for (unsigned j = 0; j < num_streams; ++j)
        if (stream == streams[j]) return true;
    return false;
}

int initialize(const camera3_device_t *cam, const camera3_callback_ops_t *cb)
{
    Lock guard(&dev.mutex);
    if (cam != &dev.camera || dev.id < 0 || dev.client || !cb ||
        !cb->notify || !cb->process_capture_result) return -EINVAL;
    dev.client = cb;
    int rc = pthread_create(&dev.thread, nullptr, [](void *) -> void * {
        dev.loop();
        return nullptr;
    }, nullptr);
    if (rc) dev.client = nullptr;
    return -rc;
}

int configure(const camera3_device_t *cam, camera3_stream_configuration_t *config)
{
    Lock guard(&dev.mutex);
    if (cam != &dev.camera || !dev.client || dev.exiting || dev.flushing ||
        !config || !config->num_streams || config->num_streams > max_outputs ||
        !config->streams || config->operation_mode != CAMERA3_STREAM_CONFIGURATION_NORMAL_MODE)
        return -EINVAL;
    unsigned jpeg = 0, processed = 0;
    for (unsigned i = 0; i < config->num_streams; ++i) {
        auto *s = config->streams[i];
        if (!s || s->stream_type != CAMERA3_STREAM_OUTPUT ||
            s->rotation != CAMERA3_STREAM_ROTATION_0 || !supported(dev.id, s->format, s->width, s->height))
            return -EINVAL;
        for (unsigned j = 0; j < i; ++j) if (s == config->streams[j]) return -EINVAL;
        if (s->format == jpeg_format) ++jpeg;
        else ++processed;
    }
    if (jpeg > 1 || processed > 2) return -EINVAL;
    while (dev.pending || dev.processing) pthread_cond_wait(&dev.event, &dev.mutex);
    if (dev.sensor.sensorId() >= 0) dev.suspend();
    dev.num_streams = config->num_streams;
    dev.streaming_mode = Readout::binned;
    // Only unambiguous 16:9 previews. Android and ordinary Camera3 clients
    // specify active-array coordinates directly, regardless of output shape.
    dev.wide_preview = processed > 0;
    for (unsigned i = 0; i < dev.num_streams; ++i) {
        auto *s = config->streams[i];
        if (s->format != jpeg_format && s->width * 9 != s->height * 16)
            dev.wide_preview = false;
        // Do not stop the sensor between interleaved 720p preview and
        // 1080p video requests. Both use the same full-width field of view.
        if (s->format != jpeg_format && s->width > 1280)
            dev.streaming_mode = Readout::full;
        s->usage |= GRALLOC_USAGE_SW_WRITE_OFTEN | GRALLOC_USAGE_HW_CAMERA_WRITE;
        s->max_buffers = max_requests;
        dev.streams[i] = s;
    }
    dev.got_settings = false;
    return 0;
}

const camera_metadata_t *defaults(const camera3_device_t *cam, int type)
{
    Lock guard(&dev.mutex);
    if (cam != &dev.camera || !dev.client || dev.exiting ||
        type <= 0 || type > CAMERA3_TEMPLATE_VIDEO_SNAPSHOT) return nullptr;
    if (!dev.templates[type]) {
        Settings s;
        s.intent = type;
        if (type == CAMERA3_TEMPLATE_STILL_CAPTURE) s.thumb = {160, 120};
        if (type == CAMERA3_TEMPLATE_VIDEO_SNAPSHOT) s.thumb = {160, 90};
        s.lens = !dev.id && rear_lens;
        if (s.lens) {
            bool video = type == CAMERA3_TEMPLATE_VIDEO_RECORD ||
                         type == CAMERA3_TEMPLATE_VIDEO_SNAPSHOT;
            s.focus.mode = video ? FocusMode::video : FocusMode::picture;
        }
        dev.templates[type] = metadata(dev.id, s, nullptr);
    }
    return dev.templates[type];
}

// Called under dev.mutex, which is released while waiting for capacity.
int enqueue(const camera3_device_t *cam, camera3_capture_request_t *req, int64_t submitted)
{
    if (cam != &dev.camera || !dev.client || !dev.num_streams || dev.exiting ||
        !req || req->input_buffer || (!req->settings && !dev.got_settings) ||
        !req->num_output_buffers || req->num_output_buffers > dev.num_streams ||
        !req->output_buffers) return -EINVAL;

    for (unsigned i = 0; i < req->num_output_buffers; ++i) {
        const auto &out = req->output_buffers[i];
        if (!dev.accepts(out.stream) || !out.buffer || !*out.buffer ||
            out.status != CAMERA3_BUFFER_STATUS_OK || out.acquire_fence < -1) return -EINVAL;
        for (unsigned j = 0; j < i; ++j)
            if (out.stream == req->output_buffers[j].stream) return -EINVAL;
    }
    while (!dev.exiting &&
           dev.pending + dev.processing >= (dev.flushing ? queue_capacity : max_requests))
        pthread_cond_wait(&dev.event, &dev.mutex);
    if (dev.exiting) return -ENODEV;
    if (req->settings) {
        dev.latest = parse(req->settings, dev.id, !dev.id && rear_lens);
        dev.got_settings = true;
    }
    Request &slot = dev.queue[(dev.head + dev.pending) % queue_capacity];
    slot.frame = req->frame_number;
    slot.submitted = submitted;
    slot.settings = dev.latest;
    // Null settings repeat controls, not one-shot triggers.
    dev.latest.focus.trigger = Trigger::idle;
    dev.latest.ae_trigger = ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER_IDLE;
    slot.count = req->num_output_buffers;
    for (unsigned i = 0; i < slot.count; ++i) {
        slot.outputs[i] = req->output_buffers[i];
        slot.handles[i] = *slot.outputs[i].buffer;
    }
    ++dev.pending;
    return 0;
}

int submit(const camera3_device_t *cam, camera3_capture_request_t *req)
{
    // Camera3 flush may overlap a call blocked on the mutex or on a full
    // pipeline. Count it before locking, until enqueued or rejected.
    ++dev.submitting;
    const int64_t submitted = monotonic_ns();
    Lock guard(&dev.mutex);
    int ret = enqueue(cam, req, submitted);
    --dev.submitting;
    pthread_cond_broadcast(&dev.event);
    return ret;
}

int flush(const camera3_device_t *cam)
{
    Lock guard(&dev.mutex);
    if (cam != &dev.camera || !dev.client || dev.exiting) return -EINVAL;
    dev.flushing = true;
    pthread_cond_broadcast(&dev.event);
    auto drain = [] {
        while (dev.submitting || dev.pending || dev.processing)
            pthread_cond_wait(&dev.event, &dev.mutex);
    };
    drain();
    if (dev.sensor.sensorId() >= 0) {
        dev.suspend();
        // Another call can arrive during sensor shutdown. Keep canceling
        // until every such buffer has been returned with its acquire fence.
        drain();
    }
    dev.flushing = false;
    pthread_cond_broadcast(&dev.event);
    return 0;
}

void dump(const camera3_device_t *, int fd)
{
    static const char status[] = "Samsung SM-T733 CAMSS RDI, binned and full RAW10\n";
    ssize_t ignored = write(fd, status, sizeof(status) - 1);
    (void)ignored;
}

camera3_device_ops_t ops = {
    .initialize = initialize,
    .configure_streams = configure,
    .register_stream_buffers = nullptr,
    .construct_default_request_settings = defaults,
    .process_capture_request = submit,
    .get_metadata_vendor_tag_ops = nullptr,
    .dump = dump,
    .flush = flush,
    .reserved = {}
};

int closeCamera(hw_device_t *hw)
{
    Lock guard(&module_lock);
    if (hw != &dev.camera.common || dev.id < 0) return -EINVAL;
    {
        Lock state(&dev.mutex);
        dev.exiting = true;
        pthread_cond_broadcast(&dev.event);
    }
    if (dev.client) pthread_join(dev.thread, nullptr);
    Lock state(&dev.mutex);
    while (dev.submitting || dev.flushing) pthread_cond_wait(&dev.event, &dev.mutex);
    for (auto &tpl : dev.templates) {
        if (tpl) free_camera_metadata(tpl);
        tpl = nullptr;
    }
    dev.id = -1;
    dev.client = nullptr;
    dev.head = dev.pending = dev.num_streams = 0;
    dev.exiting = dev.got_settings = dev.flushing = false;
    dev.chrome = dev.wide_preview = false;
    dev.latest = {};
    return 0;
}

int openForClient(const hw_module_t *module, const char *name, hw_device_t **out,
                  cros::ClientType client)
{
    Lock guard(&module_lock);
    if (!name || !out || !module || name[0] < '0' || name[0] > '1' ||
        name[1] || unsigned(name[0] - '0') >= count) return -EINVAL;
    if (dev.id >= 0) return -EBUSY;
    dev.id = sensor_ids[name[0] - '0'];
    dev.chrome = client == cros::ClientType::kChrome ||
                 client == cros::ClientType::kAshChrome ||
                 client == cros::ClientType::kLacrosChrome;
    dev.camera.common.tag = HARDWARE_DEVICE_TAG;
    dev.camera.common.version = version;
    dev.camera.common.module = const_cast<hw_module_t *>(module);
    dev.camera.common.close = closeCamera;
    dev.camera.ops = &ops;
    dev.camera.priv = &dev;
    *out = &dev.camera.common;
    return 0;
}

int openCamera(const hw_module_t *module, const char *name, hw_device_t **out)
{
    return openForClient(module, name, out, cros::ClientType::kUnknown);
}

int initModule()
{
    Lock guard(&module_lock);
    if (initialized) return 0;
    // Let cros-camera's standard failsafe handle missing sensors at boot.
    int mask = Capture::detect(&rear_lens);
    if (!mask) return -ENODEV;
    for (unsigned id = 0; id < 2; ++id) {
        if (!(mask & (1 << id))) continue;
        if (!info[id]) info[id] = characteristics(id, !id && rear_lens);
        if (!info[id]) {
            count = 0;
            return -EINVAL;
        }
        sensor_ids[count++] = id;
    }
    initialized = true;
    return 0;
}

int getInfo(int id, camera_info_t *out)
{
    if (!out || unsigned(id) >= count) return -EINVAL;
    int sensor = sensor_ids[id];
    *out = {};
    out->facing = sensor ? CAMERA_FACING_FRONT : CAMERA_FACING_BACK;
    out->orientation = sensors[sensor].rotation;
    out->device_version = version;
    out->static_camera_characteristics = info[sensor];
    out->resource_cost = 100;
    if (count == 2) {
        out->conflicting_devices_length = 1;
        out->conflicting_devices = &conflicts[id];
    }
    return 0;
}

hw_module_methods_t methods = {.open = openCamera};

} // namespace
} // namespace t733

static_assert(sizeof(camera_module_t) == 344);
static_assert(offsetof(camera_module_t, init) == 296);
static_assert(sizeof(cros::cros_camera_hal_t) == 88);
extern "C" {
// FydeOS 23.1's adapter consults CCHI for every built-in camera. We have
// no hardware privacy switch or Mojo resources. Leaving the optional
// set_privacy_switch_state null makes the adapter reject opens and close
// active devices while its software privacy switch is on.
__attribute__((visibility("default"))) cros::cros_camera_hal_t CROS_CAMERA_HAL_INFO_SYM = {
    .set_up = [](cros::CameraMojoChannelManagerToken *) {},
    .tear_down = []() {},
    .camera_device_open_ext = t733::openForClient,
};

__attribute__((visibility("default"))) camera_module_t HAL_MODULE_INFO_SYM = {
    .common = {
        .tag = HARDWARE_MODULE_TAG,
        .module_api_version = CAMERA_MODULE_API_VERSION_2_4,
        .hal_api_version = HARDWARE_HAL_API_VERSION,
        .id = CAMERA_HARDWARE_MODULE_ID,
        .name = "SM-T733 CAMSS",
        .author = "gts7fewifi",
        .methods = &t733::methods,
        .dso = nullptr,
        .reserved = {}
    },
    .get_number_of_cameras = []() -> int { return t733::count; },
    .get_camera_info = t733::getInfo,
    .set_callbacks = [](const camera_module_callbacks_t *) { return 0; },
    .get_vendor_tag_ops = [](vendor_tag_ops_t *ops) { if (ops) *ops = {}; },
    .open_legacy = nullptr,
    .set_torch_mode = [](const char *, bool) { return -ENOSYS; },
    .init = t733::initModule,
    .reserved = {}
};
}
