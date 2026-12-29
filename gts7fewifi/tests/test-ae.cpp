// SPDX-License-Identifier: GPL-2.0-only
// Feed the AE output back into a synthetic RAW10 sensor. A constant pattern
// cannot exercise the response to changed exposure and gain registers.
#include "isp.h"
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdio>

using namespace t733;

namespace {
constexpr unsigned cols = 128, rows = 96, stride = cols * 5 / 4;
uint8_t image[rows * stride];
RawFrame raw{image, stride, 0, 0, 0, cols, rows};
constexpr int max_delay = 7;

void uniform(int level)
{
    static int previous = -1;
    if (level == previous) return;
    previous = level;
    for (auto p = image; p < image + sizeof(image); p += 5) {
        p[0] = p[1] = p[2] = p[3] = level >> 2;
        p[4] = (level & 3) * 85;
    }
}

float sensitivity(unsigned sensor, int code)
{
    if (!sensor) return 1024.f / (1024 - code);
    // Q6 GC5035 analogue gain, excluding the reserved codes.
    constexpr int q6[]{64,76,90,106,0,0,0,0,126,150,179,211,250,301,358,427,499};
    assert(q6[code]);
    return q6[code] / 64.f;
}

void sequence(unsigned id, Readout type, int delay, Antibanding banding)
{
    Isp isp;
    const Mode mode = readout(id, type);
    const int step = sensors[id].exposure_step;
    const int maximum = mode.frame_lines - (id ? 16 : 10);
    const int64_t period = int64_t(mode.line_ns) * mode.frame_lines;
    int worst = 0, tested = 0;
    for (int ev = -12 * 16; ev <= 14 * 16; ++ev) {
        isp.reset(id);
        assert(isp.prepare({cols, rows, mode.line_ns, mode.frame_lines}, 0));
        // Reference illumination giving a mean of 157 at 10 ms, unity gain.
        float light = 157 * std::exp2(ev / 16.f);
        Params setting[max_delay]{};
        for (auto &s : setting) s.exposure = 10000000 / mode.line_ns / step * step;
        int last_change = 0;
        for (int i = 0; i < 60; ++i) {
            raw.timestamp = (i + 1) * period;
            const auto &active = setting[max_delay - delay];
            const auto &requested = setting[max_delay - 1];
            float sample = light * active.exposure * mode.line_ns * 1.e-7f *
                           sensitivity(id, active.gain);
            uniform(64 + int(std::min(959.f, sample) + 0.5f));
            auto next = isp.measure(raw, requested.exposure, requested.gain, maximum,
                                    false, {}, banding);
            // A 2/3-frame sensor delay plus up to four frames already
            // acquired when the HAL updates the sensor over I2C.
            if (next.exposure != requested.exposure || next.gain != requested.gain)
                isp.exposureWritten(raw.timestamp + std::max(0, delay-3) * period + 2000000, mode);
            assert(next.exposure >= step && next.exposure <= maximum && !(next.exposure % step));
            assert(next.gain >= 0 && next.gain <= sensors[id].max_gain);
            assert(next.boost >= 1.f && next.boost <= 4.f);
            if (!next.settled) last_change = i + 1;
            for (int j = 1; j < max_delay; ++j) setting[j-1] = setting[j];
            setting[max_delay-1] = next;
        }
        // Require one second of stability at normal latency, and at
        // least half a second even with four frames constantly queued.
        int deadline = delay <= 3 ? 30 : 45;
        if (last_change > deadline)
            std::fprintf(stderr, "unstable sensor=%u ns=%d delay=%d EV=%.4f lines=%d\n",
                         id, mode.line_ns, delay, ev/16., setting[max_delay-1].exposure);
        assert(last_change <= deadline);
        worst = std::max(worst, last_change);
        // Even a drastic brightness change cannot invalidate a held AE lock.
        const auto &held = setting[max_delay-1];
        for (int code : {64, 1023}) {
            uniform(code);
            auto next = isp.measure(raw, held.exposure, held.gain, maximum, true, {}, banding);
            assert(next.exposure == held.exposure && next.gain == held.gain &&
                   next.boost == held.boost && next.iso == held.iso && next.settled);
        }
        ++tested;
    }
    isp.clear();
    std::printf("PASS AE sensor=%u readout=%ux%u delay=%d samples=%d worst_frame=%d banding=%u\n",
                id, mode.w, mode.h, delay, tested, worst, unsigned(banding));
}

// Replay two observed 1080p queue age sequences and a cold 120 ms
// callback delay. The simulated register takes effect two or three
// sensor frames after the write, independently of callback timing.
void playback(unsigned id, int lag, Antibanding banding)
{
    const Mode mode = readout(id, Readout::full);
    const int64_t period = int64_t(mode.line_ns) * mode.frame_lines;
    const int step = sensors[id].exposure_step;
    const int maximum = mode.frame_lines - (id ? 16 : 10);
    constexpr int ages[][7] = {
        {0, 91250, 83150, 73150, 63950, 22850, 1000},
        {0, 86980, 95120, 95990, 86350, 41960, 18000},
        {120000, 110000, 100000, 90000, 70000, 50000, 30000}
    };
    Isp isp;
    int tested = 0, worst = 0;
    for (const auto &age : ages) {
        for (int index = 0; index <= 8; index += 2) {
            for (int ev = -12 * 4; ev <= 14 * 4; ++ev) {
                isp.reset(id);
                assert(isp.prepare({cols, rows, mode.line_ns, mode.frame_lines}, 0));
                Params current{};
                current.exposure = 10000000 / mode.line_ns / step * step;
                Params history[60]{}, requested = current;
                int last = 0;
                int64_t previous = 0;
                for (int i = 0; i < 60; ++i) {
                    raw.timestamp = (i+1) * period;
                    if (history[i].exposure) current = history[i];
                    float light = 157 * std::exp2(ev / 4.f);
                    float sample = light * current.exposure * mode.line_ns * 1.e-7f *
                                   sensitivity(id, current.gain);
                    uniform(64 + int(std::min(959.f, sample) + 0.5f));
                    const int elapsed = i - index;
                    const int delay = elapsed >= 0 && elapsed < 7 ? age[elapsed] : 0;
                    int64_t write = std::max(previous + 3000000, raw.timestamp + delay*1000 + 2000000);
                    previous = write;
                    auto next = isp.measure(raw, requested.exposure, requested.gain,
                                            maximum, false, {}, banding);
                    if (!next.settled) last = i + 1;
                    if (next.exposure != requested.exposure || next.gain != requested.gain) {
                        const int applies = int(write / period) - 1 + lag;
                        assert(applies > i && applies < 60);
                        history[applies] = next;
                        isp.exposureWritten(write, mode);
                    }
                    requested = next;
                }
                worst = std::max(worst, last);
                assert(last <= 30);
                ++tested;
            }
        }
    }
    isp.clear();
    std::printf("PASS AE backlog sensor=%u delay=%d banding=%u samples=%d worst_frame=%d\n",
                id, lag, unsigned(banding), tested, worst);
}
} // namespace

int main()
{
    for (auto sensor : {0u, 1u})
        for (auto type : {Readout::binned, Readout::full})
            for (int delay = 2; delay <= max_delay; ++delay)
                for (auto mode : {Antibanding::off, Antibanding::hz50, Antibanding::hz60})
                    sequence(sensor, type, delay, mode);
    for (auto sensor : {0u, 1u})
        for (int delay : {2, 3})
            for (auto mode : {Antibanding::off, Antibanding::hz50, Antibanding::hz60})
                playback(sensor, delay, mode);
}
