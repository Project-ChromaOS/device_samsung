// SPDX-License-Identifier: GPL-2.0-only
// Synthetic RAW10 charts. Exercise the real contrast function and state
// machine together. No camera I/O or scene-specific lens calibration.
#include "focus.h"
#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <random>

using namespace t733;
namespace {
constexpr int first = 300, last = first + 137;
constexpr unsigned W = 192, H = 96, pitch = 5 * W / 4 + 3;
constexpr Region whole{0, 0, W, H, 1}, corner{W - 1, H - 1, W, H, 1};
constexpr float pi = 3.14159265f;
using Curve = std::array<Contrast, last - first + 1>;

// Pack the four high bytes and shared low bits, with row padding.
struct Fixture {
    std::array<uint8_t, pitch * H> pixels{};
    RawFrame raw{pixels.data(), pitch, 0, 0, 0, W, H};
    std::mt19937 random;
    explicit Fixture(unsigned seed) : random(seed) {}

    template<class Sample>
    Contrast measure(Region region, int sigma, Sample value)
    {
        for (unsigned y = 0; y < H; ++y) {
            for (unsigned x = 0; x < W; x += 4) {
                auto *p = pixels.data() + y * pitch + 5 * x / 4;
                p[4] = 0;
                for (unsigned k = 0; k < 4; ++k) {
                    float v = value(x + k, y);
                    if (sigma) {
                        // Fixed-sequence, independent noise with variance
                        // close to sigma^2, from four uniform bytes.
                        auto n = random();
                        int noise = (n & 255) + ((n >> 8) & 255) +
                                    ((n >> 16) & 255) + (n >> 24);
                        v += sigma * (noise - 510) / 147.8f;
                    }
                    int code = std::clamp<int>(std::lround(v), 0, 1023);
                    p[k] = code >> 2;
                    p[4] |= (code & 3) << (2 * k);
                }
            }
        }
        return Autofocus::measure(raw, region);
    }
};

Curve chart(int bin, float period, float broad, float amplitude,
            int sigma, float angle, float phase, Region region, unsigned seed)
{
    // Analytic blur of gratings. At nominal 2.91 mm, f/1.9, 1.12 um pitch
    // the thin lens model gives a defocus diameter of roughly four pixels
    // per diopter. Use a Gaussian of equal per-axis variance. This is a
    // stress fixture, not a calibration of optical power or actuator travel.
    Fixture fixture(seed);
    Curve curve{};
    float k = 2 * pi / period, kc = 2 * pi / 64;
    float dx = k * bin * std::cos(angle), dy = k * bin * std::sin(angle);
    for (int delta = 0; delta <= last - first; ++delta) {
        const float d = delta * 10.f / (last - first);
        const float variance = 1.f + d * d;
        float a = amplitude * std::exp(-.5f * k * k * variance);
        float b = broad * std::exp(-.5f * kc * kc * variance);
        curve[delta] = fixture.measure(region, sigma, [&](unsigned x, unsigned y) {
            return 320.f + a * std::sin(dx * x + dy * y + phase) +
                   b * std::sin(kc * bin * y + 0.25f);
        });
    }
    return curve;
}

struct Sweep {
    int found = 0, missing = 0, maxError = 0, slowest = 0, totalError = 0, outliers = 0;
    template<size_t N>
    void test(const std::array<Curve, N> &curves, int peak, int pos, FocusMode mode, Region region)
    {
        Autofocus af;
        af.reset(first, last);
        const int origin = pos;
        FocusRequest req{mode, Trigger::start, 0.f, region};
        for (int i = 1; i <= 60; ++i) {
            int64_t t = i * 33333333LL;
            const Curve &curve = curves[(i + peak + origin) % N];
            auto result = af.update(req, pos, curve[std::abs(pos - peak)], true, t);
            req.trigger = Trigger::idle;
            assert(result.target >= first && result.target <= last);
            if (result.target != pos) {
                assert(result.moving);
                pos = result.target;
                af.moved(t + 1000000);
            }
            if (result.state != FocusState::locked && result.state != FocusState::failed)
                continue;
            assert(!result.moving);
            if (result.state == FocusState::failed) {
                assert(pos == origin);
                ++missing;
            } else {
                totalError += std::abs(pos - peak);
                outliers += std::abs(pos - peak) > 7;
                maxError = std::max(maxError, std::abs(pos - peak));
                ++found;
            }
            slowest = std::max(slowest, i);
            return;
        }
        assert(false && "AF did not terminate");
    }

    template<size_t N>
    void bothEnds(const std::array<Curve, N> &curves, Region region)
    {
        for (int peak = first; peak <= last; ++peak) {
            test(curves, peak, first, FocusMode::automatic, region);
            test(curves, peak, last, FocusMode::macro, region);
        }
    }
};

void flat(int light, int sigma)
{
    constexpr int origin = first + 92;
    unsigned seed = 733 + 103 * light + sigma;
    Fixture fixture(seed);
    std::array<Contrast, 128> bank{};
    for (auto &sample : bank)
        sample = fixture.measure(corner, sigma, [&](unsigned, unsigned) { return 64.f + light; });
    for (int n = 0; n < 600; ++n) {
        std::mt19937 random(seed + n);
        Autofocus af;
        af.reset(first, last);
        bool passive = n < 300;
        FocusRequest req{passive ? FocusMode::picture : FocusMode::automatic,
                         passive ? Trigger::idle : Trigger::start, 0.f, corner};
        int pos = origin, moves = 0;
        for (int i = 1; ; ++i) {
            assert(i <= 45);
            int64_t t = i * 33333333LL;
            auto result = af.update(req, pos, bank[random() % bank.size()], true, t);
            req.trigger = Trigger::idle;
            assert(result.target >= first && result.target <= last);
            if (result.target != pos) {
                ++moves;
                pos = result.target;
                af.moved(t + 1000000);
            }
            assert(result.state != FocusState::locked && result.state != FocusState::passiveFocused);
            if (result.state == (passive ? FocusState::passiveUnfocused : FocusState::failed)) {
                assert(!result.moving && pos == origin && (passive ? !moves : moves > 0));
                break;
            }
        }
    }
}
} // namespace

int main()
{
    Sweep strong;
    for (int bin : {1, 2})
        for (float period : {16.f, 24.f, 32.f})
            for (float broad : {0.f, 24.f})
                strong.bothEnds(std::array<Curve, 1>{
                    chart(bin, period, broad, 140, 0, 0, .25f, whole, 733)}, whole);
    printf("raw-focus strong found=%d missing=%d max_error=%d frames=%d total_error=%d\n",
           strong.found, strong.missing, strong.maxError, strong.slowest, strong.totalError);
    assert(strong.found == 3312 && !strong.missing && strong.maxError <= 7 && strong.slowest <= 31);
    assert(strong.totalError <= strong.found);
    // A roughly 9% modulation measured in the smallest corner window.
    // Bound the average DAC error as well as the largest single outlier.
    for (int sigma : {4, 8, 12, 16}) {
        Sweep weak;
        for (int bin : {1, 2}) {
            for (int axis = 0; axis < 4; ++axis) {
                // Different noise on consecutive frames, including the
                // confirming frame after returning to the measured peak.
                std::array<Curve, 5> curves;
                for (unsigned n = 0; n < curves.size(); ++n)
                    curves[n] = chart(bin, 24, 0, 24, sigma, axis * pi / 4, .17f + .51f * axis,
                                      corner, 733 + axis * 100 + bin * 10 + n);
                weak.bothEnds(curves, corner);
            }
        }
        printf("weak noise=%d found=%d missing=%d max_error=%d frames=%d total_error=%d over7=%d\n",
               sigma, weak.found, weak.missing, weak.maxError, weak.slowest, weak.totalError,
               weak.outliers);
        assert(weak.found == 2208 && !weak.missing && weak.slowest <= 31);
        assert(weak.maxError <= (sigma <= 8 ? 14 : 28));
        assert(weak.totalError <= weak.found * (sigma / 4 + 1 + (sigma >= 12)));
    }
    for (int light : {32, 90, 157, 280, 500})
        for (int sigma : {2, 4, 8, 12, 16, 24, 32})
            flat(light, sigma);
    puts("PASS 21000 flat RAW10 trials, no false locks, passive hunts or failed return moves");
}
