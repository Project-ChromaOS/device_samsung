// SPDX-License-Identifier: GPL-2.0-only
#include "metadata.h"
#include "encode.h"
#include <algorithm>
#include <cstdio>
#include <cmath>
#include <initializer_list>
#include <iterator>

namespace t733 {
namespace {

static_assert(int(FocusMode::off) == ANDROID_CONTROL_AF_MODE_OFF);
static_assert(int(FocusMode::automatic) == ANDROID_CONTROL_AF_MODE_AUTO);
static_assert(int(FocusMode::macro) == ANDROID_CONTROL_AF_MODE_MACRO);
static_assert(int(FocusMode::video) == ANDROID_CONTROL_AF_MODE_CONTINUOUS_VIDEO);
static_assert(int(FocusMode::picture) == ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE);
static_assert(int(Trigger::start) == ANDROID_CONTROL_AF_TRIGGER_START);
static_assert(int(Trigger::cancel) == ANDROID_CONTROL_AF_TRIGGER_CANCEL);
static_assert(int(Antibanding::off) == ANDROID_CONTROL_AE_ANTIBANDING_MODE_OFF);
static_assert(int(Antibanding::hz50) == ANDROID_CONTROL_AE_ANTIBANDING_MODE_50HZ);
static_assert(int(Antibanding::hz60) == ANDROID_CONTROL_AE_ANTIBANDING_MODE_60HZ);
static_assert(int(FocusState::inactive) == ANDROID_CONTROL_AF_STATE_INACTIVE);
static_assert(int(FocusState::passiveScan) == ANDROID_CONTROL_AF_STATE_PASSIVE_SCAN);
static_assert(int(FocusState::passiveFocused) == ANDROID_CONTROL_AF_STATE_PASSIVE_FOCUSED);
static_assert(int(FocusState::activeScan) == ANDROID_CONTROL_AF_STATE_ACTIVE_SCAN);
static_assert(int(FocusState::locked) == ANDROID_CONTROL_AF_STATE_FOCUSED_LOCKED);
static_assert(int(FocusState::failed) == ANDROID_CONTROL_AF_STATE_NOT_FOCUSED_LOCKED);
static_assert(int(FocusState::passiveUnfocused) == ANDROID_CONTROL_AF_STATE_PASSIVE_UNFOCUSED);

constexpr int formats[] = {opaque_format, yuv_format, jpeg_format};
struct Size { unsigned w, h; };
constexpr Size sizes[] = {
    {1920,1080}, {1280,960}, {1280,720}, {960,720}, {960,540}, {640,480}, {640,360}, {320,240}
};
constexpr size_t entries = (std::size(sizes) * std::size(formats) + 2) * 4;

// Use the same list for enumeration and validation. Large stills select
// full readout on demand, never an enlargement of preview pixels.
template<class Visit>
void outputs(unsigned sensor, Visit visit)
{
    const Mode full = readout(sensor, Readout::full);
    for (int f : formats) {
        if (f == jpeg_format) {
            visit(f, Size{full.w, full.h});
            visit(f, Size{full.w, full.w * 9 / 16});
        }
        for (auto size : sizes) visit(f, size);
    }
}

struct Builder {
    camera_metadata_t *data = allocate_camera_metadata(96, 8192);
    int32_t keys[96]{};
    size_t count = 0;
    bool ok = true;
    void add(uint32_t tag, int type, const void *v, size_t n)
    {
        if (!data || count >= std::size(keys) || get_camera_metadata_tag_type(tag) != type ||
            add_camera_metadata_entry(data, tag, v, n)) {
            fprintf(stderr, "T733 invalid metadata tag %x type %d\n", tag, type);
            ok = false;
            return;
        }
        keys[count++] = int32_t(tag);
    }
    void byte(uint32_t t, uint8_t v) { add(t, TYPE_BYTE, &v, 1); }
    void i32(uint32_t t, std::initializer_list<int32_t> v)
    {
        add(t, TYPE_INT32, v.begin(), v.size());
    }
    void i64(uint32_t t, std::initializer_list<int64_t> v)
    {
        add(t, TYPE_INT64, v.begin(), v.size());
    }
    void real(uint32_t t, std::initializer_list<float> v)
    {
        add(t, TYPE_FLOAT, v.begin(), v.size());
    }
    camera_metadata_t *finish()
    {
        if (ok && data && !sort_camera_metadata(data) &&
            !validate_camera_metadata_structure(data, nullptr)) return data;
        if (data) free_camera_metadata(data);
        return nullptr;
    }
};

void controls(Builder &b, int id, Settings settings)
{
    b.byte(ANDROID_COLOR_CORRECTION_ABERRATION_MODE, ANDROID_COLOR_CORRECTION_ABERRATION_MODE_OFF);
    b.byte(ANDROID_CONTROL_MODE, ANDROID_CONTROL_MODE_AUTO);
    b.byte(ANDROID_CONTROL_AE_MODE, ANDROID_CONTROL_AE_MODE_ON);
    b.byte(ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER, settings.ae_trigger);
    b.byte(ANDROID_CONTROL_AE_LOCK, settings.ae_lock);
    const auto &ae = settings.metering;
    b.i32(ANDROID_CONTROL_AE_REGIONS, {ae.x0, ae.y0, ae.x1, ae.y1, ae.weight});
    b.byte(ANDROID_CONTROL_AE_ANTIBANDING_MODE, uint8_t(settings.banding));
    b.i32(ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION, {0});
    b.i32(ANDROID_CONTROL_AE_TARGET_FPS_RANGE, {settings.min_fps, fps});
    b.byte(ANDROID_CONTROL_AF_MODE, uint8_t(settings.focus.mode));
    b.byte(ANDROID_CONTROL_AF_TRIGGER, uint8_t(settings.focus.trigger));
    if (settings.lens) {
        const auto &af = settings.focus.region;
        b.i32(ANDROID_CONTROL_AF_REGIONS, {af.x0, af.y0, af.x1, af.y1, af.weight});
    }
    b.byte(ANDROID_CONTROL_AWB_MODE, ANDROID_CONTROL_AWB_MODE_AUTO);
    b.byte(ANDROID_CONTROL_AWB_LOCK, settings.awb_lock);
    b.byte(ANDROID_CONTROL_CAPTURE_INTENT, settings.intent);
    b.byte(ANDROID_CONTROL_EFFECT_MODE, ANDROID_CONTROL_EFFECT_MODE_OFF);
    b.byte(ANDROID_CONTROL_SCENE_MODE, ANDROID_CONTROL_SCENE_MODE_DISABLED);
    b.byte(ANDROID_CONTROL_VIDEO_STABILIZATION_MODE, ANDROID_CONTROL_VIDEO_STABILIZATION_MODE_OFF);
    b.byte(ANDROID_FLASH_MODE, ANDROID_FLASH_MODE_OFF);
    b.byte(ANDROID_JPEG_QUALITY, settings.quality);
    b.i32(ANDROID_JPEG_ORIENTATION, {settings.orientation});
    b.byte(ANDROID_JPEG_THUMBNAIL_QUALITY, settings.thumb.quality);
    b.i32(ANDROID_JPEG_THUMBNAIL_SIZE, {settings.thumb.w, settings.thumb.h});
    b.real(ANDROID_LENS_APERTURE, {aperture10[id] / 10.f});
    b.real(ANDROID_LENS_FOCAL_LENGTH, {focal100[id] / 100.f});
    b.real(ANDROID_LENS_FOCUS_DISTANCE, {settings.focus.distance});
    b.byte(ANDROID_LENS_OPTICAL_STABILIZATION_MODE, ANDROID_LENS_OPTICAL_STABILIZATION_MODE_OFF);
    b.byte(ANDROID_NOISE_REDUCTION_MODE, ANDROID_NOISE_REDUCTION_MODE_OFF);
    const Mode full = readout(id, Readout::full);
    b.i32(ANDROID_SCALER_CROP_REGION, {0,0,int(full.w),int(full.h)});
    b.i32(ANDROID_SENSOR_TEST_PATTERN_MODE, {settings.bars ?
          ANDROID_SENSOR_TEST_PATTERN_MODE_COLOR_BARS : ANDROID_SENSOR_TEST_PATTERN_MODE_OFF});
    b.byte(ANDROID_STATISTICS_FACE_DETECT_MODE, ANDROID_STATISTICS_FACE_DETECT_MODE_OFF);
}

void results(Builder &b, Result r, const Settings &settings)
{
    b.byte(ANDROID_CONTROL_AE_STATE, r.ae_state);
    b.byte(ANDROID_CONTROL_AF_STATE, uint8_t(r.focus.state));
    b.byte(ANDROID_CONTROL_AWB_STATE, settings.awb_lock ? ANDROID_CONTROL_AWB_STATE_LOCKED :
                                      r.balanced ? ANDROID_CONTROL_AWB_STATE_CONVERGED :
                                                   ANDROID_CONTROL_AWB_STATE_SEARCHING);
    b.byte(ANDROID_FLASH_STATE, ANDROID_FLASH_STATE_UNAVAILABLE);
    b.i32(ANDROID_JPEG_SIZE, {r.jpeg_bytes});
    b.byte(ANDROID_LENS_STATE, r.focus.moving ? ANDROID_LENS_STATE_MOVING :
                                               ANDROID_LENS_STATE_STATIONARY);
    b.byte(ANDROID_REQUEST_PIPELINE_DEPTH, 3);
    b.i64(ANDROID_SENSOR_EXPOSURE_TIME, {r.exposure_ns});
    b.i64(ANDROID_SENSOR_FRAME_DURATION, {r.frame_duration});
    b.i32(ANDROID_SENSOR_SENSITIVITY, {r.iso});
    b.i64(ANDROID_SENSOR_TIMESTAMP, {r.timestamp});
    b.byte(ANDROID_STATISTICS_SCENE_FLICKER, ANDROID_STATISTICS_SCENE_FLICKER_NONE);
}
} // namespace

bool supported(unsigned sensor, int format, unsigned w, unsigned h)
{
    bool valid = false;
    outputs(sensor, [&](int f, Size size) {
        valid |= f == format && size.w == w && size.h == h;
    });
    return valid;
}

camera_metadata_t *metadata(int id, Settings settings, const Result *result)
{
    Builder b;
    if (result) settings.focus.distance = result->focus.distance;
    controls(b, id, settings);
    if (result) results(b, *result, settings);
    return b.finish();
}

Settings parse(const camera_metadata_t *input, unsigned sensor, bool lens)
{
    Settings s;
    const Mode active = readout(sensor, Readout::full);
    camera_metadata_ro_entry_t e{};
    auto readByte = [&](uint32_t tag, uint8_t &out) {
        if (!find_camera_metadata_ro_entry(input, tag, &e) && e.count == 1 && e.type == TYPE_BYTE)
            out = e.data.u8[0];
    };
    readByte(ANDROID_CONTROL_CAPTURE_INTENT, s.intent);
    readByte(ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER, s.ae_trigger);
    if (s.ae_trigger > ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER_CANCEL)
        s.ae_trigger = ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER_IDLE;
    uint8_t banding = uint8_t(s.banding);
    readByte(ANDROID_CONTROL_AE_ANTIBANDING_MODE, banding);
    if (banding <= uint8_t(Antibanding::hz60)) s.banding = Antibanding(banding);
    auto region = [&](uint32_t tag) {
        Region area{};
        if (!find_camera_metadata_ro_entry(input, tag, &e) && e.count == 5 && e.type == TYPE_INT32) {
            auto v = e.data.i32;
            area = {v[0],v[1],v[2],v[3],v[4]};
        }
        return area.valid(active.w, active.h) ? area : Region{};
    };
    uint8_t lock = 0;
    readByte(ANDROID_CONTROL_AE_LOCK, lock);
    s.ae_lock = lock == ANDROID_CONTROL_AE_LOCK_ON;
    uint8_t awb_lock = 0;
    readByte(ANDROID_CONTROL_AWB_LOCK, awb_lock);
    s.awb_lock = awb_lock == ANDROID_CONTROL_AWB_LOCK_ON;
    s.metering = region(ANDROID_CONTROL_AE_REGIONS);
    s.lens = lens;
    if (lens) {
        uint8_t mode = ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE, trigger = 0;
        readByte(ANDROID_CONTROL_AF_MODE, mode);
        readByte(ANDROID_CONTROL_AF_TRIGGER, trigger);
        if (mode <= uint8_t(FocusMode::picture)) s.focus.mode = FocusMode(mode);
        if (trigger <= uint8_t(Trigger::cancel)) s.focus.trigger = Trigger(trigger);
        s.focus.region = region(ANDROID_CONTROL_AF_REGIONS);
        if (!find_camera_metadata_ro_entry(input, ANDROID_LENS_FOCUS_DISTANCE, &e) &&
            e.count == 1 && e.type == TYPE_FLOAT && std::isfinite(e.data.f[0]))
            s.focus.distance = std::clamp(e.data.f[0], 0.f, maxFocus);
    }
    if (!find_camera_metadata_ro_entry(input, ANDROID_SENSOR_TEST_PATTERN_MODE, &e) &&
        e.count == 1 && e.type == TYPE_INT32)
        s.bars = e.data.i32[0] == ANDROID_SENSOR_TEST_PATTERN_MODE_COLOR_BARS;
    readByte(ANDROID_JPEG_QUALITY, s.quality);
    s.quality = std::clamp<uint8_t>(s.quality, 1, 100);
    readByte(ANDROID_JPEG_THUMBNAIL_QUALITY, s.thumb.quality);
    s.thumb.quality = std::clamp<uint8_t>(s.thumb.quality, 1, 100);
    if (!find_camera_metadata_ro_entry(input, ANDROID_JPEG_THUMBNAIL_SIZE, &e) &&
        e.count == 2 && e.type == TYPE_INT32) {
        Thumbnail thumb{e.data.i32[0], e.data.i32[1], s.thumb.quality};
        if (thumb.supported()) s.thumb = thumb;
    }
    if (!find_camera_metadata_ro_entry(input, ANDROID_JPEG_ORIENTATION, &e) &&
        e.count == 1 && e.type == TYPE_INT32 && e.data.i32[0] % 90 == 0)
        s.orientation = (e.data.i32[0] % 360 + 360) % 360;
    if (!find_camera_metadata_ro_entry(input, ANDROID_CONTROL_AE_TARGET_FPS_RANGE, &e) &&
        e.count == 2 && e.type == TYPE_INT32 && e.data.i32[0] == 15) s.min_fps = 15;
    return s;
}

camera_metadata_t *characteristics(int id, bool lens)
{
    Builder b;
    b.byte(ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL, ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL_LIMITED);
    b.byte(ANDROID_REQUEST_AVAILABLE_CAPABILITIES, ANDROID_REQUEST_AVAILABLE_CAPABILITIES_BACKWARD_COMPATIBLE);
    b.byte(ANDROID_COLOR_CORRECTION_AVAILABLE_ABERRATION_MODES, ANDROID_COLOR_CORRECTION_ABERRATION_MODE_OFF);
    b.byte(ANDROID_CONTROL_AVAILABLE_MODES, ANDROID_CONTROL_MODE_AUTO);
    b.byte(ANDROID_CONTROL_AE_AVAILABLE_MODES, ANDROID_CONTROL_AE_MODE_ON);
    constexpr uint8_t banding[] = {
        ANDROID_CONTROL_AE_ANTIBANDING_MODE_OFF,
        ANDROID_CONTROL_AE_ANTIBANDING_MODE_50HZ, ANDROID_CONTROL_AE_ANTIBANDING_MODE_60HZ
    };
    b.add(ANDROID_CONTROL_AE_AVAILABLE_ANTIBANDING_MODES, TYPE_BYTE, banding, std::size(banding));
    b.i32(ANDROID_CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES, {15, fps, fps, fps});
    b.i32(ANDROID_CONTROL_AE_COMPENSATION_RANGE, {0, 0});
    camera_metadata_rational_t step{0, 1};
    b.add(ANDROID_CONTROL_AE_COMPENSATION_STEP, TYPE_RATIONAL, &step, 1);
    b.byte(ANDROID_CONTROL_AE_LOCK_AVAILABLE, 1);
    constexpr uint8_t focus_modes[] = {
        ANDROID_CONTROL_AF_MODE_OFF, ANDROID_CONTROL_AF_MODE_AUTO, ANDROID_CONTROL_AF_MODE_MACRO,
        ANDROID_CONTROL_AF_MODE_CONTINUOUS_VIDEO, ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE
    };
    b.add(ANDROID_CONTROL_AF_AVAILABLE_MODES, TYPE_BYTE, focus_modes,
          lens ? std::size(focus_modes) : 1);
    b.byte(ANDROID_CONTROL_AWB_AVAILABLE_MODES, ANDROID_CONTROL_AWB_MODE_AUTO);
    b.byte(ANDROID_CONTROL_AWB_LOCK_AVAILABLE, ANDROID_CONTROL_AWB_LOCK_AVAILABLE_TRUE);
    b.byte(ANDROID_CONTROL_AVAILABLE_EFFECTS, ANDROID_CONTROL_EFFECT_MODE_OFF);
    b.byte(ANDROID_CONTROL_AVAILABLE_SCENE_MODES, ANDROID_CONTROL_SCENE_MODE_DISABLED);
    b.byte(ANDROID_CONTROL_AVAILABLE_VIDEO_STABILIZATION_MODES, ANDROID_CONTROL_VIDEO_STABILIZATION_MODE_OFF);
    b.i32(ANDROID_CONTROL_MAX_REGIONS, {1, 0, lens ? 1 : 0});
    b.byte(ANDROID_FLASH_INFO_AVAILABLE, ANDROID_FLASH_INFO_AVAILABLE_FALSE);
    b.add(ANDROID_JPEG_AVAILABLE_THUMBNAIL_SIZES, TYPE_INT32, thumbnail_sizes,
          std::size(thumbnail_sizes));
    b.i32(ANDROID_JPEG_MAX_SIZE, {jpegCapacity(id)});
    b.byte(ANDROID_LENS_FACING, id == 0 ? ANDROID_LENS_FACING_BACK : ANDROID_LENS_FACING_FRONT);
    b.real(ANDROID_LENS_INFO_AVAILABLE_APERTURES, {aperture10[id] / 10.f});
    b.real(ANDROID_LENS_INFO_AVAILABLE_FOCAL_LENGTHS, {focal100[id] / 100.f});
    b.byte(ANDROID_LENS_INFO_AVAILABLE_OPTICAL_STABILIZATION, ANDROID_LENS_OPTICAL_STABILIZATION_MODE_OFF);
    b.real(ANDROID_LENS_INFO_HYPERFOCAL_DISTANCE, {0.f});
    b.real(ANDROID_LENS_INFO_MINIMUM_FOCUS_DISTANCE, {lens ? maxFocus : 0.f});
    b.byte(ANDROID_LENS_INFO_FOCUS_DISTANCE_CALIBRATION, ANDROID_LENS_INFO_FOCUS_DISTANCE_CALIBRATION_UNCALIBRATED);
    b.byte(ANDROID_NOISE_REDUCTION_AVAILABLE_NOISE_REDUCTION_MODES, ANDROID_NOISE_REDUCTION_MODE_OFF);
    b.i32(ANDROID_REQUEST_MAX_NUM_INPUT_STREAMS, {0});
    b.i32(ANDROID_REQUEST_MAX_NUM_OUTPUT_STREAMS, {0, 2, 1});
    b.i32(ANDROID_REQUEST_PARTIAL_RESULT_COUNT, {1});
    b.byte(ANDROID_REQUEST_PIPELINE_MAX_DEPTH, max_requests + 2);
    b.real(ANDROID_SCALER_AVAILABLE_MAX_DIGITAL_ZOOM, {1.f});
    b.byte(ANDROID_SCALER_CROPPING_TYPE, ANDROID_SCALER_CROPPING_TYPE_CENTER_ONLY);
    int32_t config[entries]{};
    int64_t durations[entries]{}, stalls[entries]{};
    unsigned i = 0;
    outputs(id, [&](int f, Size size) {
        config[i] = f;
        config[i+1] = size.w;
        config[i+2] = size.h;
        config[i+3] = ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT;
        for (int j = 0; j < 3; ++j) durations[i+j] = stalls[i+j] = config[i+j];
        durations[i+3] = frame_ns;
        stalls[i+3] = f == jpeg_format ? (size.w > 1280 ? 850000000 : 100000000) : 0;
        i += 4;
    });
    b.add(ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS, TYPE_INT32, config, entries);
    b.add(ANDROID_SCALER_AVAILABLE_MIN_FRAME_DURATIONS, TYPE_INT64, durations, entries);
    b.add(ANDROID_SCALER_AVAILABLE_STALL_DURATIONS, TYPE_INT64, stalls, entries);
    b.i32(ANDROID_SENSOR_AVAILABLE_TEST_PATTERN_MODES,
          {ANDROID_SENSOR_TEST_PATTERN_MODE_OFF, ANDROID_SENSOR_TEST_PATTERN_MODE_COLOR_BARS});
    const Mode full = readout(id, Readout::full);
    b.i32(ANDROID_SENSOR_INFO_ACTIVE_ARRAY_SIZE, {0,0,int(full.w),int(full.h)});
    b.i32(ANDROID_SENSOR_INFO_PRE_CORRECTION_ACTIVE_ARRAY_SIZE, {0,0,int(full.w),int(full.h)});
    b.i32(ANDROID_SENSOR_INFO_PIXEL_ARRAY_SIZE, {int(full.w), int(full.h)});
    b.real(ANDROID_SENSOR_INFO_PHYSICAL_SIZE, {full.w * 0.00112f, full.h * 0.00112f});
    b.byte(ANDROID_SENSOR_INFO_COLOR_FILTER_ARRANGEMENT, ANDROID_SENSOR_INFO_COLOR_FILTER_ARRANGEMENT_RGGB);
    b.i64(ANDROID_SENSOR_INFO_EXPOSURE_TIME_RANGE,
          {sensors[id].line_ns * sensors[id].exposure_step, sensors[id].line_ns * (id ? 1992 : 5218)});
    b.i64(ANDROID_SENSOR_INFO_MAX_FRAME_DURATION, {full.line_ns * full.frame_lines});
    b.i32(ANDROID_SENSOR_INFO_SENSITIVITY_RANGE, {100, Isp::iso(id, sensors[id].max_gain, 4.f)});
    b.byte(ANDROID_SENSOR_INFO_TIMESTAMP_SOURCE, ANDROID_SENSOR_INFO_TIMESTAMP_SOURCE_UNKNOWN);
    b.i32(ANDROID_SENSOR_ORIENTATION, {sensors[id].rotation});
    b.byte(ANDROID_STATISTICS_INFO_AVAILABLE_FACE_DETECT_MODES, ANDROID_STATISTICS_FACE_DETECT_MODE_OFF);
    b.i32(ANDROID_STATISTICS_INFO_MAX_FACE_COUNT, {0});
    b.i32(ANDROID_SYNC_MAX_LATENCY, {ANDROID_SYNC_MAX_LATENCY_UNKNOWN});

    // Derive the lists from the actual request and result writers.
    Builder keys;
    controls(keys, id, Settings{.lens = lens});
    b.add(ANDROID_REQUEST_AVAILABLE_REQUEST_KEYS, TYPE_INT32, keys.keys, keys.count);
    results(keys, {}, {});
    b.add(ANDROID_REQUEST_AVAILABLE_RESULT_KEYS, TYPE_INT32, keys.keys, keys.count);
    b.ok &= keys.ok;
    if (keys.data) free_camera_metadata(keys.data);
    b.add(ANDROID_REQUEST_AVAILABLE_CHARACTERISTICS_KEYS, TYPE_INT32, b.keys, b.count);
    return b.finish();
}

} // namespace t733
