// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <hardware/camera3.h>
#include "encode.h"

namespace t733 {
constexpr unsigned max_outputs = 3;
constexpr unsigned max_requests = 4;
constexpr uint32_t version = CAMERA_DEVICE_API_VERSION_3_4;
constexpr int64_t frame_ns = 1000000000 / fps;
constexpr int yuv_format = HAL_PIXEL_FORMAT_YCbCr_420_888;
constexpr int opaque_format = HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED;
constexpr int jpeg_format = HAL_PIXEL_FORMAT_BLOB;

struct Settings {
    uint8_t intent = ANDROID_CONTROL_CAPTURE_INTENT_PREVIEW;
    uint8_t quality = 90;
    Thumbnail thumb{};
    bool lens = false, ae_lock = false, awb_lock = false, bars = false;
    Antibanding banding = Antibanding::hz50;
    FocusRequest focus{};
    Region metering{};
    uint8_t ae_trigger = ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER_IDLE;
    int32_t orientation = 0;
    int32_t min_fps = fps;
};

// AE stays in auto mode on this tablet. A client may start precapture
// and autofocus together. No flash or implicit post-metering lock.
class Precapture {
    bool pending = false;
public:
    uint8_t update(const Settings &settings, bool settled)
    {
        if (settings.ae_lock) {
            pending = false;
            return ANDROID_CONTROL_AE_STATE_LOCKED;
        }
        if (settings.ae_trigger == ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER_CANCEL) {
            pending = false;
            return ANDROID_CONTROL_AE_STATE_INACTIVE;
        }
        // Report START even in stable light. Some Camera2 clients wait
        // for PRECAPTURE to appear and then disappear before taking a JPEG.
        if (settings.ae_trigger == ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER_START)
            pending = true;
        else if (settled)
            pending = false;
        if (pending) return ANDROID_CONTROL_AE_STATE_PRECAPTURE;
        return settled ? ANDROID_CONTROL_AE_STATE_CONVERGED : ANDROID_CONTROL_AE_STATE_SEARCHING;
    }
};

struct Result {
    int64_t timestamp;
    int64_t exposure_ns;
    int iso;
    int jpeg_bytes;
    bool balanced;
    uint8_t ae_state = ANDROID_CONTROL_AE_STATE_SEARCHING;
    FocusResult focus{};
    int64_t frame_duration = frame_ns;
};

bool supported(unsigned sensor, int format, unsigned w, unsigned h);
camera_metadata_t *characteristics(int sensor, bool lens);
camera_metadata_t *metadata(int sensor, Settings settings, const Result *result);
Settings parse(const camera_metadata_t *input, unsigned sensor, bool lens);
} // namespace t733
