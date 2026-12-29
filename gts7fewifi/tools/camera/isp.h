// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "focus.h"

namespace t733 {
enum class Antibanding : uint8_t { off, hz50, hz60 };

struct Yuv {
    uint8_t *y, *cb, *cr;
    size_t y_stride, c_stride, c_step;
};

struct Color {
    uint8_t r, g, b;
};
static_assert(sizeof(Color) == 3);

struct Params {
    int exposure, gain;
    float red, blue, boost;
    int iso;
    bool settled, balanced;
};

class Isp {
public:
    Isp() = default;
    Isp(const Isp &) = delete;
    Isp &operator=(const Isp &) = delete;
    void reset(unsigned id);
    bool prepare(Mode mode, size_t output_pixels);
    void exposureWritten(int64_t now, Mode mode)
    {
        feedback_after = now + 2LL * mode.frame_lines * mode.line_ns;
    }
    void clear();
    // Returns settings for a subsequent frame. Pixel data never leaves the HAL
    // except in the request's gralloc buffers.
    Params measure(const RawFrame &frame, int lines, int gain, int limit,
                   bool locked = false, Region metering = {},
                   Antibanding banding = Antibanding::off, bool awb_lock = false);
    bool render(const RawFrame &frame);
    bool yuv(const Yuv &dst, unsigned w, unsigned h);
    bool rgb(uint8_t *dst, size_t stride, unsigned w, unsigned h, bool bgr);
    const Color *scale(unsigned w, unsigned h);
    static int iso(unsigned id, int gain, float boost);
private:
    struct Workspace {
        Color *pixels = nullptr;
        size_t capacity = 0;
        void clear();
        bool reserve(size_t count, bool prefault = false);
    };
    Workspace image, scaled;
    // Demosaicing two rows needs only one extra row on either side.
    uint8_t mosaic[4][max_width + 4];
    uint8_t curve[3][1024];
    unsigned sensor = 0, cooldown = 0, frames = 0;
    int line_ns = 0;
    int64_t feedback_after = 0;
    Antibanding applied = Antibanding::off;
    unsigned image_w = 0, image_h = 0, scaled_w = 0, scaled_h = 0;
    float red = 1.6f, blue = 1.5f, boost = 1.f;
    void curves();
};
} // namespace t733
