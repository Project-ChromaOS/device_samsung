// SPDX-License-Identifier: GPL-2.0-only
#include "focus.h"
#include <cassert>
#include <cmath>
#include <cstdio>
#include <limits>
#include <initializer_list>

using namespace t733;

namespace {
constexpr int far = 305, near = 443;
constexpr int pitch = width * 5 / 4 + 11;
uint8_t data[pitch * height];
RawFrame raw{data, pitch, 0, 0, 0};

// The left side has a variable-contrast line pattern, the right side is flat.
void target(int contrast)
{
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; x += 4) {
            auto *p = data + y * pitch + x * 5 / 4;
            for (int j = 0; j < 4; ++j)
                p[j] = 100 + (x < width/2 ? ((x/12) & 1 ? contrast : -contrast) : 0);
            p[4] = 0;
        }
    }
}

struct Bench {
    Autofocus af;
    int pos = far, moves = 0;
    int64_t t = 0, movedAt = -1000000000;
    FocusRequest req{};
    FocusResult result{};
    Bench() { af.reset(far,near); }
    void step(Contrast c, bool exposed = true)
    {
        t += 33333333;
        result = af.update(req, pos, c, exposed, t);
        assert(result.target >= far && result.target <= near);
        assert(result.distance >= 0 && result.distance <= maxFocus);
        if (result.target != pos) {
            assert(result.moving);
            pos = result.target;
            ++moves;
            af.moved(t + 1000000);
            movedAt = t;
        }
        req.trigger = Trigger::idle;
    }
    void frame(int peak)
    {
        // Model two frames of lens travel with invalid sharpness readings.
        float x = (pos - peak) / 22.f;
        step({t - movedAt < 60000000 ? 0.8f : 0.001f + 0.07f / (1 + x*x), 150});
    }
};
} // namespace

int main()
{
    Region left{12, 12, 312, 200, 900}, right{1024, 12, 1200, 200, 1};
    assert(left.valid() && right.valid() && !Region{}.valid());
    target(10);
    auto soft = Autofocus::measure(raw, left);
    target(30);
    auto sharp = Autofocus::measure(raw, left);
    assert(soft.score > 0 && sharp.score > 5 * soft.score);
    assert(!Autofocus::measure(raw, right).score);
    assert(!Autofocus::measure(raw, {width-1,height-1,width,height,1}).score);
    assert(Autofocus::measure(raw, {-1,0,INT32_MAX,INT32_MAX,1001}).score > 0);
    for (int peak = far; peak <= near; ++peak) {
        Bench b;
        b.req.mode = FocusMode::automatic;
        b.frame(peak);
        assert(!b.moves && b.result.state == FocusState::inactive);
        b.req.trigger = Trigger::start;
        for (int i = 0; i < 40; ++i) b.frame(peak);
        assert(b.result.state == FocusState::locked && !b.result.moving);
        assert(std::abs(b.pos - peak) <= 7 && b.moves <= 10);
        int hold = b.pos;
        for (int i = 0; i < 90; ++i) b.step({0,0});
        assert(b.pos == hold);
        b.req.trigger = Trigger::cancel;
        b.frame(peak);
        assert(b.result.state == FocusState::inactive);
    }
    Bench b;
    b.req.mode = FocusMode::picture;
    for (int i = 0; i < 90; ++i) b.step({0,0});
    assert(!b.moves && b.result.state == FocusState::passiveUnfocused);
    for (int i = 0; i < 60; ++i) b.frame(near);
    assert(b.result.state == FocusState::passiveFocused && b.pos == near);
    b.req.trigger = Trigger::start;
    b.frame(near);
    assert(b.result.state == FocusState::locked);
    b.req.trigger = Trigger::cancel;
    for (int i = 0; i < 50; ++i) b.frame(far);
    assert(b.result.state == FocusState::passiveFocused && b.pos == far);
    b.req.mode = FocusMode::video;
    b.frame(near);
    b.req.trigger = Trigger::start;
    b.frame(near);
    assert(b.result.state == FocusState::failed);
    b.req.mode = FocusMode::off;
    b.req.distance = 999;
    b.step({0,0});
    assert(b.pos == near && b.result.state == FocusState::inactive);
    b.req.distance = std::numeric_limits<float>::quiet_NaN();
    b.step({0,0});
    assert(b.pos == far);
    b.req.mode = FocusMode::automatic;
    b.req.trigger = Trigger::start;
    for (int i = 0; i < 50; ++i) b.step({0.02f,230.f}, false);
    assert(b.result.state == FocusState::failed && b.pos == far);
    // Moving the metering rectangle cannot release the AF lock. A new
    // trigger while in AUTO can reacquire, and CANCEL must still release.
    for (auto mode : {FocusMode::automatic, FocusMode::macro, FocusMode::picture, FocusMode::video}) {
        Bench h;
        h.req.mode = mode;
        h.req.region = left;
        bool continuous = mode == FocusMode::picture || mode == FocusMode::video;
        if (continuous) {
            for (int i = 0; i < 50; ++i) h.frame(398);
            assert(h.result.state == FocusState::passiveFocused);
        }
        h.req.trigger = Trigger::start;
        for (int i = 0; i < 50; ++i) h.frame(398);
        assert(h.result.state == FocusState::locked);
        int lockedAt = h.pos;
        h.req.region = right;
        for (int i = 0; i < 120; ++i) {
            h.frame(far);
            assert(h.result.state == FocusState::locked && !h.result.moving && h.pos == lockedAt);
        }
        h.req.trigger = Trigger::start;
        for (int i = 0; i < 50; ++i) h.frame(far);
        assert(h.pos == (continuous ? lockedAt : far) && h.result.state == FocusState::locked);
        h.req.trigger = Trigger::cancel;
        h.frame(near);
        assert(h.result.state == (continuous ? FocusState::passiveScan : FocusState::inactive));
        h.req.mode = FocusMode::automatic;
        h.req.trigger = Trigger::start;
        for (int i = 0; i < 5; ++i) h.step({0, 0});
        assert(h.result.state == FocusState::failed);
        h.req.region = left;
        h.frame(near);
        assert(h.result.state == FocusState::failed);
        h.req.mode = FocusMode::off;
        h.frame(near);
        assert(h.result.state == FocusState::inactive);
    }
    // A changed ROI while scanning must not silently drop an AUTO trigger.
    {
        Bench h;
        h.req.mode = FocusMode::automatic;
        h.req.trigger = Trigger::start;
        h.req.region = left;
        for (int i = 0; i < 10; ++i) h.frame(near);
        assert(h.result.state == FocusState::activeScan);
        h.req.region = right;
        for (int i = 0; i < 45; ++i) h.frame(far);
        assert(h.result.state == FocusState::locked && h.pos == far);
    }
    puts("PASS AF lock survives ROI changes, scan retarget, trigger and cancel in all modes");
    for (auto mode : {FocusMode::picture, FocusMode::video}) {
        Bench h;
        h.req.mode = mode;
        h.req.trigger = Trigger::start;
        h.frame(near);
        assert(h.result.state == FocusState::failed && h.moves == 0);
        h.req.trigger = Trigger::cancel;
        for (int i = 0; i < 60; ++i) h.frame(near);
        assert(h.result.state == FocusState::passiveFocused && h.pos == near);
    }
    puts("PASS continuous AF trigger before first passive result and recovery");
    // A camera app can change the metering window while a scan is moving.
    // Neither a flat replacement ROI nor slow requests should leave the lens
    // parked halfway through the sweep. Repeated new regions must not extend
    // the same trigger's deadline indefinitely.
    int errors = 0;
    for (auto mode : {FocusMode::automatic, FocusMode::macro}) {
        for (int scenario = 0; scenario < 6; ++scenario) {
            Bench h;
            const int initial = h.pos = near - 12;
            h.req = {mode, Trigger::start, 0.f, left};
            int endFrame = 0;
            for (int i = 0; i < 80; ++i) {
                Contrast c = {0.f, 144.f};
                if (scenario == 0 && i == 8) h.req.region = right;
                if (scenario == 1 && i >= 8) {
                    h.req.region = right;
                    c.light = 0;
                }
                if (scenario == 2) h.req.region = i % 2 ? left : right;
                if (scenario == 3) h.req.trigger = Trigger::start;
                if (scenario == 4) {
                    h.t += 236666667;
                    c.score = 0.001f;
                }
                if (scenario == 5) c.light = 1.f;
                h.step(c);
                if (h.result.state == FocusState::failed) {
                    endFrame = i + 1;
                    break;
                }
            }
            bool valid = endFrame && h.t <= 2000000000LL && !h.result.moving &&
                         h.pos == initial && (scenario == 5 ? !h.moves : h.moves > 0);
            printf("%s AF recovery mode=%u case=%d pos=%d initial=%d moves=%d frame=%d ms=%lld\n",
                   valid ? "PASS" : "FAIL", unsigned(mode), scenario, h.pos, initial, h.moves,
                   endFrame, static_cast<long long>(h.t / 1000000));
            if (!valid) ++errors;
        }
    }
    // Tap elsewhere just as the lens approaches its provisional peak.
    // A different, high-contrast region would pass a simple final threshold
    // even though the samples that identified the peak all came from left.
    unsigned late = 0;
    for (auto mode : {FocusMode::automatic, FocusMode::macro, FocusMode::picture, FocusMode::video}) {
        const bool continuous = mode == FocusMode::picture || mode == FocusMode::video;
        const int origin = 362;
        for (int peak = 350; peak < near; ++peak) {
            Bench start;
            start.pos = origin;
            start.req = {mode, continuous ? Trigger::idle : Trigger::start, 0.f, left};
            int lastMove = 0, end = 0;
            for (int frame = 1; frame <= 45; ++frame) {
                int before = start.pos;
                start.frame(peak);
                if (start.pos != before) lastMove = frame;
                if (start.result.state == (continuous ? FocusState::passiveFocused : FocusState::locked)) {
                    end = frame;
                    break;
                }
            }
            assert(end > lastMove && std::abs(start.pos - peak) <= 7);
            for (int tap = lastMove + 1; tap <= end; ++tap) {
                for (bool trigger : {false, true}) {
                    Bench trial;
                    trial.pos = origin;
                    trial.req = {mode, continuous ? Trigger::idle : Trigger::start, 0.f, left};
                    int settled = 0;
                    for (int frame = 1; frame <= 75; ++frame) {
                        if (frame == 2 && mode == FocusMode::picture && trigger)
                            trial.req.trigger = Trigger::start;
                        if (frame == tap) {
                            trial.req.region = right;
                            if (trigger && mode != FocusMode::picture)
                                trial.req.trigger = Trigger::start;
                        }
                        const auto moved = trial.movedAt;
                        if (frame < tap) trial.frame(peak);
                        else if (!continuous || trigger) trial.step({0.068f,150});
                        else trial.frame(far+6);
                        if (trial.movedAt != moved)
                            assert(trial.t - moved >= lens_settle_ns);
                        if (trial.result.state == FocusState::activeScan ||
                            trial.result.state == FocusState::passiveScan) continue;
                        assert(frame >= tap);
                        if (continuous && !trigger) {
                            assert(trial.result.state == FocusState::passiveFocused);
                            assert(std::abs(trial.pos - (far+6)) <= 7);
                        } else {
                            assert(trial.result.state == FocusState::failed);
                            if (mode == FocusMode::video) {
                                assert(frame == tap && trial.pos == start.pos);
                            } else {
                                assert(!trial.result.moving && trial.pos == origin && frame <= 45);
                            }
                        }
                        settled = frame;
                        break;
                    }
                    assert(settled);
                    ++late;
                }
            }
        }
    }
    printf("PASS %u final AF retargets, pending triggers, video hold and passive reacquisition\n", late);
    // A detail visible in only one frame (including the final fine
    // sample) must not produce FOCUSED_LOCKED after it has disappeared.
    int flashes = 0;
    for (int flash = 0; flash < 33; ++flash) {
        Bench h;
        const int initial = h.pos = near - 42;
        h.req = {FocusMode::automatic, Trigger::start, 0.f, right};
        for (int i = 0; i < 60; ++i) h.step({i == flash ? 0.04f : 0.f, 140.f});
        if (h.result.state != FocusState::failed || h.pos != initial || h.result.moving)
            ++flashes;
    }
    printf("%s AF transient false locks=%d/33\n", flashes ? "FAIL" : "PASS", flashes);
    errors += flashes;
    assert(errors == 0);
    puts("PASS focus ROI, 139 contrast peaks, latency, locks, cancel, low light and manual bounds");
}
