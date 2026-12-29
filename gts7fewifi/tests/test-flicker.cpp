// SPDX-License-Identifier: GPL-2.0-only
// Evaluate integration time and gain against a rolling-shutter model.
// The lamp's intensity varies at twice the mains frequency. Integrating
// over a whole number of periods suppresses horizontal stripes.
#include "isp.h"
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <iterator>

using namespace t733;
namespace {
constexpr int w = 128, pitch = w * 5 / 4;
constexpr double pi = 3.14159265358979323846;
uint8_t image[max_height * pitch];

float sensitivity(unsigned sensor, int code)
{
    if (!sensor) return 1024.f / (1024 - code);
    constexpr int gain[]{64, 76, 90, 106, 0, 0, 0, 0, 126, 150, 179, 211, 250, 301, 358, 427, 499};
    assert(code >= 0 && unsigned(code) < std::size(gain) && gain[code]);
    return gain[code] / 64.f;
}

double response(int mains, double exposure)
{
    const double phi = 2 * pi * mains * exposure;
    return phi > 0 ? sin(phi) / phi : 1;
}

void row(int y, double value)
{
    int level = std::clamp(int(value + 64.5), 64, 1023);
    uint8_t *p = image + y * pitch;
    for (int x = 0; x < w; x += 4, p += 5) {
        p[0] = p[1] = p[2] = p[3] = level >> 2;
        p[4] = (level & 3) * 85;
    }
}

struct Lamp {
    unsigned id;
    Mode mode;
    RawFrame raw;
    int step, ceiling;
    Params history[3]{};
    double seconds;
    explicit Lamp(unsigned sensor, Readout type) :
        id(sensor), mode(readout(id,type)),
        raw{image, pitch, 0, 1000000000, 0, w, mode.h == 1232 ? 1224u : mode.h},
        step(sensors[id].exposure_step), ceiling(mode.frame_lines - (id ? 16 : 10)),
        seconds(mode.line_ns * 1.e-9)
    {
        for (auto &s : history) {
            s.exposure = 10000000 / mode.line_ns / step * step;
            s.boost = 1;
        }
    }
    void feed(int mains, double desired, double depth, double phase, int lag, bool texture)
    {
        const auto &s = history[3 - lag];
        const double shutter = s.exposure * seconds;
        const double average = 157 * shutter / desired * sensitivity(id, s.gain);
        const double modulation = depth * response(mains, shutter);
        for (unsigned y = 4; y + 1 < raw.h; y += 8) {
            double angle = 4 * pi * mains * (raw.timestamp * 1.e-9 + y * seconds - shutter / 2) + phase;
            double pattern = texture ? 0.75 + 0.5 * ((y / 56) % 2) : 1.0;
            double code = average * pattern * (1 + modulation * std::sin(angle));
            row(y,code);
            row(y+1,code);
        }
        raw.timestamp += int64_t(mode.line_ns) * mode.frame_lines;
        ++raw.sequence;
    }
    void push(Params p)
    {
        assert(p.exposure >= step && p.exposure <= ceiling && !(p.exposure % step));
        assert(p.gain >= 0 && p.gain <= sensors[id].max_gain);
        assert(p.boost >= 1.f && p.boost <= 4.f);
        history[0] = history[1];
        history[1] = history[2];
        history[2] = p;
    }
};

// Begin at a stable 15 ms integration. A frequency change must take
// effect without a brightness transient, including after an AE lock.
void transitions(unsigned id, Readout type)
{
    Lamp lamp(id, type);
    Isp isp;
    isp.reset(id);
    assert(isp.prepare(lamp.mode, 0));
    for (auto &p : lamp.history)
        p.exposure = int(0.015 / lamp.seconds / lamp.step) * lamp.step;
    auto frame = [&](Antibanding banding, bool locked, double desired) {
        lamp.feed(50, desired, 0, 0, 2, false);
        const auto &prev = lamp.history[2];
        Params p = isp.measure(lamp.raw, prev.exposure, prev.gain, lamp.ceiling,
                               locked, {}, banding);
        if (locked) {
            assert(p.settled && p.exposure == prev.exposure && p.gain == prev.gain);
            assert(p.boost == prev.boost);
        }
        lamp.push(p);
        return p;
    };
    for (auto mode : {Antibanding::hz50, Antibanding::hz60, Antibanding::hz50, Antibanding::off}) {
        for (int i = 0; i < 5; ++i) frame(mode, true, 0.001);
        for (int i = 0; i < 8; ++i) frame(mode, false, 0.015);
        auto p = frame(mode, false, 0.015);
        double period = mode == Antibanding::hz50 ? 0.010 :
                        mode == Antibanding::hz60 ? 1. / 120 : 0.015;
        assert(p.settled && std::abs(p.exposure * lamp.seconds - period) < 0.00015);
        double total = p.exposure * lamp.seconds * sensitivity(id, p.gain) * p.boost;
        assert(std::abs(total - 0.015) < 0.0002);
    }
    for (auto mode : {Antibanding::hz50, Antibanding::hz60}) {
        for (int i = 0; i < 40; ++i) frame(mode, false, 0.003);
        auto bright = frame(mode, false, 0.003);
        assert(bright.settled && std::abs(bright.exposure * lamp.seconds - 0.003) < 0.0005);
        for (int i = 0; i < 40; ++i) frame(mode, false, 2.0);
        auto dark = frame(mode, false, 2.0);
        double longest = mode == Antibanding::hz50 ? 0.030 : 0.025;
        assert(dark.settled && std::abs(dark.exposure * lamp.seconds - longest) < 0.00005);
        assert(dark.gain == sensors[id].max_gain && dark.boost == 4.f);
    }
    isp.clear();
    printf("PASS AE transition camera=%u height=%u lock, 50/60 Hz, off, short and dark\n",
           id, lamp.mode.h);
}
}

int main()
{
    for (unsigned id : {0u, 1u}) for (auto type : {Readout::binned, Readout::full}) {
        transitions(id, type);
        for (int mains : {50, 60}) {
            unsigned samples = 0, before = 0;
            double worst = 0, error = 0;
            int latest = 0;
            const Antibanding match = mains == 50 ? Antibanding::hz50 : Antibanding::hz60;
            for (int target : {13, 16, 18, 23, 27, 30, 37, 68, 135, 350})
            for (int delay : {2, 3})
            for (double phase : {0., 1., 2., 3., 4., 5.})
            for (bool texture : {false, true})
            for (auto banding : {Antibanding::off, match}) {
                Lamp lamp(id, type);
                Isp isp;
                isp.reset(id);
                assert(isp.prepare({w, lamp.raw.h, lamp.mode.line_ns, lamp.mode.frame_lines}, 0));
                for (int i = 0; i < 60; ++i) {
                    lamp.feed(mains, target / 1000., 0.65, phase, delay, texture);
                    const auto &prev = lamp.history[2];
                    Params p = isp.measure(lamp.raw, prev.exposure, prev.gain, lamp.ceiling,
                                           false, {}, banding);
                    if (banding == match && !p.settled) latest = std::max(latest, i + 1);
                    lamp.push(p);
                }
                isp.clear();
                const auto &last = lamp.history[2];
                double exposure = last.exposure * lamp.seconds;
                double contrast = 0.65 * std::abs(response(mains, exposure));
                if (banding == Antibanding::off) {
                    before += contrast > 0.01;
                    continue;
                }
                worst = std::max(worst, contrast);
                double actual = exposure * sensitivity(id, last.gain) * last.boost;
                error = std::max(error, std::abs(1000 * actual / target - 1));
                ++samples;
            }
            printf("Flicker sensor=%u height=%u mains=%d cases=%u off_over_1pct=%u "
                   "peak=%.6f error=%.4f worst_frame=%d\n",
                   id, readout(id, type).h, mains, samples, before, worst, error, latest);
            assert(samples == 240 && before >= 100);
            assert(worst < 0.001 && error < 0.15 && latest <= 30);
        }
    }
}
