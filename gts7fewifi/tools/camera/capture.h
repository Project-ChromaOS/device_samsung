// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace t733 {
constexpr int width = 1280;
constexpr int height = 720;
constexpr int fps = 30;
constexpr unsigned min_raw_buffers = 4;
constexpr unsigned max_raw_buffers = min_raw_buffers + 2;
constexpr int64_t lens_settle_ns = 75000000;

struct Sensor {
    const char *name;
    const char *phy;
    int rotation;
    int pattern;
    int line_ns;
    int exposure_step;
    int unity_gain;
    int max_gain;
};
// The stock camera module angles refer to the portrait panel. Ash reports
// rotation relative to the right-side-up landscape desktop. Chromium adds
// that rotation for the front camera and subtracts it for the rear.
constexpr Sensor sensors[] = {
    {"imx355", "msm_csiphy0", 0, 2, 6375, 1, 0, 896},
    {"gc5035", "msm_csiphy4", 0, 1, 16667, 4, 0, 16},
};

enum class Readout { preview, binned, full, crop1080 };

struct Mode {
    unsigned w, h;
    int line_ns, frame_lines;
    bool operator==(const Mode &) const = default;
};
constexpr Mode readout(unsigned sensor, Readout type)
{
    if (!sensor) {
        if (type == Readout::full) return {3264, 2448, 12750, 2615};
        if (type == Readout::binned) return {1640, 1232, 6375, 5228};
        if (type == Readout::crop1080) return {1920, 1080, 12750, 2615};
        return {width, height, 6375, 5228};
    }
    if (type == Readout::full) return {2592, 1944, 16667, 2008};
    if (type == Readout::binned) return {1296, 972, 16667, 2008};
    if (type == Readout::crop1080) return {};
    return {width, height, 16667, 2000};
}

constexpr int max_width = readout(0, Readout::full).w;
constexpr int max_height = readout(0, Readout::full).h;

struct RawFrame {
    const uint8_t *data;
    uint32_t stride;
    uint32_t sequence;
    int64_t timestamp;
    unsigned index;
    unsigned w = width, h = height;

    bool valid() const
    {
        return data && w >= 80 && h >= 80 && w <= max_width && h <= max_height &&
               !(w % 4) && !(h % 2) && stride >= w * 5 / 4 && stride <= 8192;
    }

    RawFrame active() const
    {
        // IMX355 bins the whole 3280x2464 array. Match the 8 pixel inset
        // of its full 3264x2448 mode without changing the Bayer phase.
        RawFrame result = *this;
        if (w == 1640 && h == 1232 && valid()) {
            result.data += 4 * stride + 5;
            result.w -= 8;
            result.h -= 8;
        }
        return result;
    }

    // Preserve the Bayer phase and a one-row demosaicing border around
    // the visible 16:9 image. Measure exposure and AF before this crop.
    RawFrame wide() const
    {
        RawFrame result = *this;
        if (valid() && w % 16 == 0 && h > w * 9 / 16 + 4) {
            unsigned inset = ((h - w * 9 / 16) / 2 - 1) & ~1u;
            result.data += inset * stride;
            result.h -= 2 * inset;
        }
        return result;
    }
};

// Session-local controls only. No image, user buffer or open descriptor is
// retained while a sensor is idle or the client reconfigures its streams.
struct CaptureState {
    int exposure_ns = 0, gain = 0;
    int focus = 0, far = 0, near = 0;
    bool valid() const { return exposure_ns > 0; }
};

class Capture {
public:
    static int detect(bool *focus = nullptr);
    int start(unsigned id, bool bars = false, Readout mode = Readout::preview,
              CaptureState saved = {}, bool continuous_full = false);
    CaptureState state() const;
    int switchMode(Readout type);
    int read(RawFrame *frame);
    int release(const RawFrame &frame);
    int setExposure(int lines, int gain);
    int setFocus(int position);
    bool hasLens() const { return lens >= 0; }
    int farLimit() const { return far; }
    int nearLimit() const { return near; }
    int focusPosition() const { return focus; }
    void stop();

    int exposure = 0, max_exposure = 0, gain = 0;
    int sensorId() const { return sensor_id; }
    Mode format() const { return mode; }
    unsigned bufferCount() const { return buffer_count; }

private:
    struct Slot { void *addr = nullptr; size_t len = 0; };
    Slot buffers[max_raw_buffers];
    unsigned buffer_count = 0;
    int media = -1, sensor = -1, video = -1;
    int lens = -1, far = 0, near = 0, focus = 0;
    int sensor_id = -1;
    Mode mode{};
    unsigned src[2] = {}, dst[2] = {}, stride = 0;
    bool streaming = false, test_pattern = false;
    int setup(unsigned id, bool bars, CaptureState saved, bool continuous_full);
    void releaseGraph(bool keep_lens);
    int queue(unsigned index);
};

int64_t monotonic_ns();
} // namespace t733
