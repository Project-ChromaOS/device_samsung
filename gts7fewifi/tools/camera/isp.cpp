// SPDX-License-Identifier: GPL-2.0-only
// A small software pipeline for the SM7325 RDI stream. No tuning files.
#include "isp.h"
#include "pixels.h"
#include <algorithm>
#include <math.h>
#include <stdlib.h>
#include <string.h>

namespace t733 {
using std::clamp;
using std::min;
using std::max;

// Measured with minimum integration and unity gain on both modules.
constexpr int black = 64;
constexpr float max_boost = 4.0f;

// GC5035 coarse gain (Q6). The sensor skips codes 4..7. See the register
// table in rockchip-linux/kernel, drivers/media/i2c/gc5035.c.
static constexpr int gc_gain[] = {
    64, 76, 90, 106, 0, 0, 0, 0, 126, 150, 179, 211, 250, 301, 358, 427, 499
};

static float linearGain(unsigned sensor, int code)
{
    return sensor == 0 ? 1024.f / (1024 - code) : gc_gain[code] / 64.f;
}

static int gainCode(unsigned sensor, float factor)
{
    if (sensor == 0) return clamp(int(1024.5f - 1024.f / factor), 0, 896);
    for (int i = sensors[1].max_gain; i > 0; --i)
        if (gc_gain[i] && gc_gain[i] <= factor * 64.f) return i;
    return 0;
}

// Relative sensitivity, with unity gain reported as ISO 100.
int Isp::iso(unsigned id, int gain, float boost)
{
    return int(100 * linearGain(id, gain) * boost + 0.5f);
}

void Isp::Workspace::clear()
{
    if (!pixels) return;
    explicit_bzero(pixels, capacity * sizeof(Color));
    free(pixels);
    pixels = nullptr;
    capacity = 0;
}

bool Isp::Workspace::reserve(size_t count, bool prefault)
{
    if (!count || count > max_width * max_height) return false;
    if (count <= capacity) return true;
    clear();
    pixels = static_cast<Color *>(malloc(count * sizeof(Color)));
    if (!pixels) return false;
    capacity = count;
    if (prefault) explicit_bzero(pixels, capacity * sizeof(Color));
    return true;
}

// Commit the RGB and largest scaled output before starting the sensor.
// Video requests can list a small preview first. Growing the temporary
// output twice while the first frame is in flight can overrun the VFE.
bool Isp::prepare(Mode mode, size_t output_pixels)
{
    if (mode.w < 80 || mode.h < 80 || mode.w > max_width || mode.h > max_height ||
        mode.w % 4 || mode.h % 2 || output_pixels > mode.w * mode.h) return false;
    image_w = image_h = scaled_w = scaled_h = 0;
    line_ns = mode.line_ns;
    feedback_after = 0;
    return image.reserve(mode.w * mode.h, true) &&
           (!output_pixels || scaled.reserve(output_pixels, true));
}

void Isp::clear()
{
    image.clear();
    scaled.clear();
    explicit_bzero(mosaic, sizeof(mosaic));
    image_w = image_h = scaled_w = scaled_h = 0;
}

void Isp::reset(unsigned id)
{
    clear();
    sensor = id;
    line_ns = sensors[id].line_ns;
    feedback_after = 0;
    applied = Antibanding::off;
    frames = cooldown = scaled_w = scaled_h = 0;
    red = 1.6f;
    blue = 1.5f;
    boost = 1.0f;
}

static int level(const uint8_t *p, int pixel)
{
    return (p[pixel] << 2) | ((p[4] >> (pixel * 2)) & 3);
}

// Light intensity repeats twice per mains cycle. Round the *total*
// duration to a writable integration, not each individual period.
// Keep short exposures intact when even one period would clip highlights.
static int integrate(int lines, int step, int ns, Antibanding banding)
{
    if (banding == Antibanding::off || ns <= 0) return lines;
    const int64_t second = 1000000000;
    const int64_t quantum = int64_t(step) * ns * (banding == Antibanding::hz50 ? 100 : 120);
    const int64_t cycles = ((lines / step) * quantum + (quantum - 1) / 2) / second;
    if (!cycles) return lines;
    return int((cycles * second + quantum / 2) / quantum) * step;
}

Params Isp::measure(const RawFrame &frame, int lines, int gain, int limit,
                    bool locked, Region metering, Antibanding banding, bool awb_lock)
{
    if (!frame.valid()) return {};
    const int width = frame.w, height = frame.h;
    unsigned hist[64]{}, samples = 0, light = 0;
    unsigned rs = 0, gs = 0, bs = 0;
    const bool directed = metering.valid(width, height);
    if (!directed) metering = {width/4,height/4,3*width/4,3*height/4,1};
    // One touch region contributes roughly half the exposure weight. Do
    // not let an individual saturated pixel dominate a very small area.
    const int area = (metering.x1-metering.x0) * (metering.y1-metering.y0);
    const int extra = directed ? clamp(width * height / area, 1, 192) : 1;
    for (int y = 4; y + 1 < height; y += 8) {
        const uint8_t *p = frame.data + y * frame.stride;
        for (int x = 4; x < width; x += 8) {
            const uint8_t *a = p + x * 5 / 4;
            const uint8_t *b = a + frame.stride;
            int r = max(0, level(a, 0) - black);
            int g = max(0, (level(a, 1) + level(b, 0) + 1) / 2 - black);
            int bl = max(0, level(b, 1) - black);
            int weight = 1 + extra * (x >= metering.x0 && x < metering.x1 &&
                                      y >= metering.y0 && y < metering.y1);
            hist[g >> 4] += weight;
            light += weight * g;
            samples += weight;
            // Grey world only on non-clipped, non-black samples.
            if (min(min(r, g), bl) >= 5 && max(max(r, g), bl) < 870) {
                rs += r;
                gs += g;
                bs += bl;
            }
        }
    }

    // Do not consume warm-up frames under a lock or without usable colour.
    // Exposure and white balance can converge (or be locked) independently.
    bool balanced = true;
    if (!awb_lock && gs > 12000) {
        const float rate = ++frames <= 4 ? 0.45f : 0.07f;
        const float r = clamp(float(gs) / rs, 1.0f, 3.2f);
        const float b = clamp(float(gs) / bs, 1.0f, 3.2f);
        red += rate * (r - red);
        blue += rate * (b - blue);
        balanced = fabsf(r - red) <= 0.08f * r && fabsf(b - blue) <= 0.08f * b;
    }

    unsigned bright = 63, count = 0;
    while (bright && (count += hist[bright]) < samples / 100) --bright;
    float mean = float(light) / samples;
    float effective = max(mean, (16 * bright + 8) * 0.135f) * boost;
    float ratio = 157.f / max(effective, 1.f);
    float current = lines * linearGain(sensor, gain) * boost;
    const Sensor &s = sensors[sensor];
    const int ceiling = integrate(limit, s.exposure_step, line_ns, banding);
    float top = ceiling * linearGain(sensor, s.max_gain) * max_boost;
    // When changing frequency a shorter integration may carry enough gain
    // to use a whole period of the new frequency. Rebalance it once.
    const bool aligned = applied == banding &&
                         lines == integrate(lines, s.exposure_step, line_ns, banding);
    const bool stable = (ratio > 0.88f && ratio < 1.12f) ||
                  (ratio > 1 && current >= top * 0.998f) ||
                  (ratio < 1 && lines <= s.exposure_step && gain == 0 && boost == 1.f);
    // A late consumer can receive several frames already in the VFE
    // when exposure was changed. Count two sensor periods from the
    // completed register writes as well as the software step cooldown.
    const bool stale = feedback_after && frame.timestamp <= feedback_after;
    if (cooldown) {
        --cooldown;
    } else if (!stale && !locked && (!stable || !aligned)) {
        // Wait for the sensor's two-frame control latency before measuring
        // the effect of the last step. Keep analogue gain low in bright light.
        // A mode change may require a new integration even at target brightness.
        float step = stable ? 1.f : clamp(1.f + 0.82f * (ratio - 1.f), 0.18f, 4.f);
        // Near sensor saturation, the actual illumination can greatly
        // exceed the metered value. Use the existing maximum down-step.
        if (mean > 850.f) step = 0.18f;
        float desired = clamp(current * step, float(s.exposure_step), top);
        // Quantize down, then supply the fractional remainder with gain.
        // Rounding up would require a gain below unity. In bright scenes
        // this could keep requesting the same integration indefinitely.
        int target = clamp(int(desired), s.exposure_step, ceiling);
        target -= target % s.exposure_step;
        target = integrate(target, s.exposure_step, line_ns, banding);
        // Saturated whites at the shortest integration need no residual gain.
        if (target == s.exposure_step && mean > 850.f) desired = target;
        int coarse = gainCode(sensor, max(desired / target, 1.f));
        boost = clamp(desired / (target * linearGain(sensor, coarse)), 1.f, max_boost);
        lines = target;
        gain = coarse;
        applied = banding;
        cooldown = 2;
    }
    return {lines, gain, red, blue, boost, iso(sensor, gain, boost),
            locked || (!stale && stable && aligned && !cooldown), balanced};
}

void Isp::curves()
{
    const float gains[] = {red, 1.f, blue};
    for (int c = 0; c < 3; ++c) {
        float k = boost * gains[c] / (1023 - black);
        for (int i = 0; i < 1024; ++i) {
            float v = clamp((i - black) * k, 0.f, 1.f);
            float y = v <= 0.0031308f ? 12.92f * v : 1.055f * powf(v, 1.f/2.4f) - 0.055f;
            curve[c][i] = uint8_t(y * 255.f + 0.5f);
        }
    }
}

bool Isp::render(const RawFrame &frame)
{
    image_w = image_h = scaled_w = scaled_h = 0;
    if (!frame.valid() || !image.reserve(frame.w * frame.h)) return false;
    const int width = frame.w, height = frame.h;
    curves();
    auto unpack = [&](int y) {
        uint8_t *dst = mosaic[y % 4] + 2;
        const uint8_t *p = frame.data + y * frame.stride;
        const uint8_t *even = curve[y & 1], *odd = curve[(y & 1) + 1];
        for (int x = 0; x < width; x += 4, p += 5) {
            // Read the shared low bits once before writing the group.
            const uint8_t group[] = {even[level(p, 0)], odd[level(p, 1)],
                                     even[level(p, 2)], odd[level(p, 3)]};
            memcpy(dst+x, group, sizeof(group));
        }
        dst[-1] = dst[1];
        dst[width] = dst[width - 2];
    };
    // RGGB. Mirror the one-pixel border to preserve colour phase.
    unpack(0);
    for (int y = 0; y < height; y += 2) {
        unpack(y + 1);
        if (y + 2 < height) unpack(y + 2);
        const uint8_t *a = mosaic[(y ? y - 1 : 1) % 4] + 2;
        const uint8_t *b = mosaic[y % 4] + 2;
        const uint8_t *c = mosaic[(y + 1) % 4] + 2;
        const uint8_t *d = mosaic[(y + 2 < height ? y + 2 : y) % 4] + 2;
        Color *u = image.pixels + y * width, *v = u + width;
        pixels::demosaic(a, b, c, d, u, v, width);
    }
    image_w = width;
    image_h = height;
    return true;
}

// Centre-crop each aspect ratio within the same active array. Never upscale.
const Color *Isp::scale(unsigned w, unsigned h)
{
    const unsigned width = image_w, height = image_h;
    if (!w || !h || w > width || h > height || (w | h) % 2) return nullptr;
    if (w == width && h == height) return image.pixels;
    if (w == scaled_w && h == scaled_h) return scaled.pixels;
    unsigned crop_w = min(unsigned(width), height * w / h);
    unsigned crop_h = min(unsigned(height), width * h / w);
    if (crop_w < w || crop_h < h) return nullptr;
    scaled_w = scaled_h = 0;
    if (!scaled.reserve(w * h)) return nullptr;
    unsigned left = (width - crop_w) / 2, top = (height - crop_h) / 2;
    // Sample at output pixel centres with Q8 bilinear weights.
    unsigned xs[max_width];
    for (unsigned x = 0; x < w; ++x)
        xs[x] = (left << 8) + (2 * x + 1) * 128 * crop_w / w - 128;
#if defined(__aarch64__) && !defined(T733_SCALAR)
    pixels::ScaleBlock blocks[max_width/8];
    bool vector = pixels::prepare(blocks,xs,width,w);
    bool reduced = !vector && pixels::prepare(blocks,xs,width,w,32);
#endif
    for (unsigned y = 0; y < h; ++y) {
        unsigned yy = (top << 8) + (2 * y + 1) * 128 * crop_h / h - 128;
        const Color *a = image.pixels + (yy >> 8) * width;
        const Color *b = image.pixels + min((yy >> 8) + 1, unsigned(height-1)) * width;
        unsigned fy = yy & 255;
        Color *row = scaled.pixels + y * w;
        unsigned x = 0;
#if defined(__aarch64__) && !defined(T733_SCALAR)
        if (vector)
            for (; x+8 <= w; x+=8) pixels::scale8(a,b,row+x,blocks[x/8],fy);
        else if (reduced)
            for (; x+8 <= w; x+=8) pixels::reduce8(a,b,row+x,blocks[x/8],fy);
#endif
        pixels::scalarScale(a,b,row,width,xs,fy,x,w);
    }
    scaled_w = w;
    scaled_h = h;
    return scaled.pixels;
}

bool Isp::yuv(const Yuv &dst, unsigned w, unsigned h)
{
    if (!dst.y || !dst.cb || !dst.cr || dst.y_stride < w ||
        (dst.c_step != 1 && dst.c_step != 2) || dst.c_stride < w/2 * dst.c_step)
        return false;
    const Color *pixels = scale(w, h);
    if (!pixels) return false;
    // BT.601 limited range. Use component pointers so NV12, NV21 and
    // three-plane buffers can share a conversion without a copy.
    for (unsigned y = 0; y < h; y += 2) {
        auto *uy = dst.y + y * dst.y_stride, *vy = uy + dst.y_stride;
        auto *cb = dst.cb + y/2 * dst.c_stride, *cr = dst.cr + y/2 * dst.c_stride;
        const Color *a = pixels + y * w, *b = a + w;
        pixels::yuv(a,b,uy,vy,cb,cr,dst.c_step,w);
    }
    return true;
}

bool Isp::rgb(uint8_t *dst, size_t stride, unsigned w, unsigned h, bool bgr)
{
    if (!dst || stride < 4u * w) return false;
    const Color *pixels = scale(w, h);
    if (!pixels) return false;
    for (unsigned y = 0; y < h; y++) {
        uint8_t *p = dst + y * stride;
        for (unsigned x = 0; x < w; ++x) {
            Color c = pixels[y * w + x];
            p[4*x] = bgr ? c.b : c.r;
            p[4*x+1] = c.g;
            p[4*x+2] = bgr ? c.r : c.b;
            p[4*x+3] = 255;
        }
    }
    return true;
}

} // namespace t733
