// SPDX-License-Identifier: GPL-2.0-only
// Check V4L2 focus control with the sensors generating colour bars.
// The kernel verifies each write against the DW9808 DAC register.
#include "focus.h"
#include <algorithm>
#include <cstdlib>
#include <cerrno>
#include <cstdio>
#include <unistd.h>

using namespace t733;

// Use the production AF object, rear sensor clock and DW9808 driver.
// The IMX355 stays in test-pattern mode. A separate synthetic chart varies
// contrast with the acknowledged DAC command. This checks the positive AF
// path and actual request timing, not mechanical travel or optical focus.
static Contrast chart(int pos, int target, int span)
{
    constexpr unsigned side = 96, pitch = side * 5 / 4;
    uint8_t pixels[side * pitch];
    const int amplitude = std::max(0, (span - 2 * std::abs(pos - target)) * 180 / span);
    for (unsigned y = 0; y < side; ++y) {
        for (unsigned x = 0; x < side; x += 4) {
            uint8_t *p = pixels + y * pitch + x * 5 / 4;
            int value = 320 + (x & 8 ? amplitude : -amplitude);
            p[0] = p[1] = p[2] = p[3] = value >> 2;
            p[4] = (value & 3) * 0x55;
        }
    }
    RawFrame image{pixels, pitch, 0, 0, 0, side, side};
    return Autofocus::measure(image, {0, 0, side, side, 1});
}

static int exercise(Capture &cap, FocusMode mode, int percent)
{
    int far = cap.farLimit(), near = cap.nearLimit(), span = near - far;
    if (!cap.hasLens() || span <= 0) return -ENODEV;
    const bool passive = mode == FocusMode::picture || mode == FocusMode::video;
    const int goal = far + (span * percent + 50) / 100;
    const int initial = cap.focusPosition();
    Autofocus af;
    af.reset(far, near);
    FocusRequest request{mode, passive ? Trigger::idle : Trigger::start};
    int64_t begin = 0, last = 0;
    unsigned seq = 0;
    int moves = 0, locked = 0, settled = 0;
    double elapsed = 0;
    for (int n = 1; n <= 60; ++n) {
        RawFrame frame{};
        int ret = cap.read(&frame);
        if (ret) return ret;
        ret = cap.release(frame);
        if (ret) return ret;
        if (last && (frame.sequence != seq + 1 || frame.timestamp <= last ||
                     frame.timestamp - last > 50000000)) return -EIO;
        if (!begin) begin = frame.timestamp;
        last = frame.timestamp;
        seq = frame.sequence;
        int pos = cap.focusPosition();
        Contrast c = chart(pos, locked ? initial : goal, span);
        if (n == 1 && (passive ? !c.score : c.score != 0.f)) return -EINVAL;
        auto result = af.update(request, pos, c, true, last);
        request.trigger = Trigger::idle;
        if (result.target < far || result.target > near) return -ERANGE;
        if (result.target != pos) {
            if (!result.moving || locked) return -EIO;
            ret = cap.setFocus(result.target);
            if (ret) return ret;
            if (cap.focusPosition() != result.target) return -EIO;
            af.moved(monotonic_ns());
            ++moves;
        }
        if (!locked) {
            if (last - begin > 2000000000LL) return -ETIMEDOUT;
            if (result.state == (passive ? FocusState::passiveScan : FocusState::activeScan))
                continue;
            if (result.state != (passive ? FocusState::passiveFocused : FocusState::locked) ||
                result.moving || std::abs(pos - goal) > 7 || moves < 6 || moves > 10)
                return -EIO;
            locked = pos;
            settled = n;
            elapsed = (last - begin) / 1.e6;
            if (passive) request.trigger = Trigger::start;
        } else {
            if (result.state != FocusState::locked || result.moving || pos != locked)
                return -EIO;
            if (n == settled + 4) {
                printf("PASS synthetic AF mode=%u start=%d target=%d locked=%d moves=%d "
                       "frames=%d ms=%.2f held=4\n",
                       unsigned(mode), initial, goal, locked, moves, settled, elapsed);
                return 0;
            }
        }
    }
    return -ETIMEDOUT;
}

// Change regions after the final move, before the original subject has
// been confirmed. The replacement region has strong but constant edges at
// every DAC setting. It cannot confirm the original peak.
static int lateTap(Capture &cap)
{
    const int far = cap.farLimit(), near = cap.nearLimit(), span = near - far;
    const int initial = cap.focusPosition(), goal = far + (span * 34 + 50) / 100;
    if (!cap.hasLens() || span <= 0 || std::abs(initial - goal) <= 7) return -EINVAL;
    Autofocus af;
    af.reset(far, near);
    FocusRequest request{FocusMode::automatic, Trigger::start, 0.f, {12, 12, 312, 200, 900}};
    int64_t begin = 0, last = 0, moved = 0, held = 0;
    unsigned seq = 0;
    int moves = 0, changed = 0, provisional = 0;
    for (int n = 1; n <= 60; ++n) {
        RawFrame frame{};
        int ret = cap.read(&frame);
        if (ret) return ret;
        ret = cap.release(frame);
        if (ret) return ret;
        if (last && (frame.sequence != seq + 1 || frame.timestamp <= last ||
                     frame.timestamp - last > 50000000)) return -EIO;
        if (!begin) begin = frame.timestamp;
        last = frame.timestamp;
        seq = frame.sequence;
        const int pos = cap.focusPosition();
        // The first move goes to infinity, then six coarse moves, two
        // refinements and a final move to the provisional peak.
        if (!changed && moves == 10) {
            if (std::abs(pos - goal) > 7 || pos == initial ||
                last - moved >= lens_settle_ns) return -EIO;
            changed = n;
            provisional = pos;
            request.region = {1024, 12, 1200, 200, 900};
        }
        Contrast c = chart(changed ? goal : pos, goal, span);
        auto result = af.update(request, pos, c, true, last);
        request.trigger = Trigger::idle;
        if (result.target < far || result.target > near) return -ERANGE;
        if (result.target != pos) {
            if (!result.moving || (moved && last - moved < lens_settle_ns)) return -EIO;
            if (changed) {
                if (moves != 10 || result.target != initial) return -EIO;
                held = last - moved;
            }
            ret = cap.setFocus(result.target);
            if (ret) return ret;
            if (cap.focusPosition() != result.target) return -EIO;
            moved = monotonic_ns();
            af.moved(moved);
            ++moves;
        }
        if (result.state == FocusState::activeScan) continue;
        if (result.state != FocusState::failed || result.moving || !changed ||
            moves != 11 || pos != initial || last - begin > 2000000000LL ||
            last - moved < lens_settle_ns) return -EIO;
        printf("PASS late AF tap start=%d target=%d provisional=%d tap=%d "
               "restored=%d frames=%d wait_ms=%.2f total_ms=%.2f\n",
               initial, goal, provisional, changed, pos, n, held / 1.e6,
               (last - begin) / 1.e6);
        return 0;
    }
    return -ETIMEDOUT;
}

static int check(Capture &capture, bool sweep)
{
    if (!capture.hasLens()) return -ENODEV;
    int far = capture.farLimit(), near = capture.nearLimit();
    printf("Lens range far=%d near=%d start=%d\n", far, near, capture.focusPosition());
    if (far < 1 || near <= far || near > 1023 || capture.focusPosition() != far)
        return -ERANGE;
    if (capture.setFocus(far - 1) != -ERANGE || capture.setFocus(near + 1) != -ERANGE)
        return -EIO;
    for (int step = 0; step <= (sweep ? 16 : 0); ++step) {
        int n = step <= 8 ? step : 16 - step;
        int position = far + ((near - far) * n + 4) / 8;
        int ret = capture.setFocus(position);
        if (ret) return ret;
        if (capture.focusPosition() != position) return -EIO;
        for (int j = 0; j < 2; ++j) {
            RawFrame frame{};
            ret = capture.read(&frame);
            if (ret) return ret;
            ret = capture.release(frame);
            if (ret) return ret;
        }
    }
    return 0;
}

int main()
{
    setvbuf(stdout, nullptr, _IOLBF, 0);
    bool lens = false;
    if (Capture::detect(&lens) != 3 || !lens) return 2;
    Capture cam;
    for (int i = 0; i < 3; ++i) {
        int ret = cam.start(i % 2, true);
        if (ret) return 3;
        if (i == 1) {
            if (cam.hasLens() || cam.setFocus(0) != -ENODEV) ret = -EIO;
        } else {
            ret = check(cam, !i);
            if (!i && !ret) ret = exercise(cam, FocusMode::automatic, 85);
            if (!i && !ret) ret = exercise(cam, FocusMode::macro, 15);
            if (!i && !ret) ret = exercise(cam, FocusMode::picture, 34);
            if (!i && !ret) ret = exercise(cam, FocusMode::video, 58);
            if (!i && !ret) ret = lateTap(cam);
        }
        cam.stop();
        printf("Lens round=%d rc=%d\n", i, ret);
        if (ret) return 4;
        usleep(400000);
    }
    puts("PASS lens DAC sweep, limits, front isolation and reopen");
    return 0;
}
