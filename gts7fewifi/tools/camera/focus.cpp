// SPDX-License-Identifier: GPL-2.0-only
// Contrast autofocus on the two green phases of packed RGGB10.
#include "focus.h"
#include <algorithm>
#include <cmath>

namespace t733 {
bool Region::valid(int w, int h) const
{
    return weight > 0 && weight <= 1000 && x0 >= 0 && y0 >= 0 &&
           x1 > x0 && y1 > y0 && x1 <= w && y1 <= h;
}

// Chromium 150 CameraDeviceDelegate::SetPointsOfInterest undoes rotation
// and expands the normalized preview coordinates to the whole active array.
// Map that rectangle back to the 16:9 window used by Isp::scale. Do this
// before projecting to binned RAW, so switching readout keeps the same ROI.
Region Region::fromWidePreview(Mode active) const
{
    if (active.w > max_width || active.h > max_height || active.w % 16 ||
        active.w * 3 != active.h * 4 || !valid(active.w, active.h)) return {};
    const int height = active.h, visible = active.w * 9 / 16;
    const int top = (height - visible) / 2;
    return {x0, top + y0 * visible / height, x1,
            top + (y1 * visible + height - 1) / height, weight};
}

Region Region::project(Mode active, const RawFrame &frame) const
{
    if (active.w > max_width || active.h > max_height ||
        !valid(active.w, active.h) || !frame.valid()) return {};
    // Round outwards so a single pixel in the active array is never lost.
    return {int(x0 * frame.w / active.w), int(y0 * frame.h / active.h),
            int((x1 * frame.w + active.w - 1) / active.w),
            int((y1 * frame.h + active.h - 1) / active.h), weight};
}

namespace {
struct Green {
    int a, b;
};

// Average each green phase separately over 4x4 pixels. Only the upper eight
// bits are needed. The two phases see the same edges with independent noise.
Green green(const uint8_t *p, size_t stride)
{
    const auto *q = p + stride * 2;
    return {p[1] + p[3] + q[1] + q[3],
            p[stride] + p[stride+2] + q[stride] + q[stride+2]};
}

int edge(Green x, Green y, int64_t &disagreement)
{
    int a = x.a - y.a, b = x.b - y.b;
    disagreement += (a - b) * (a - b);
    return a * b;
}
} // namespace

Contrast Autofocus::measure(const RawFrame &raw, Region area)
{
    if (!raw.valid()) return {};
    const int width = raw.w, height = raw.h;
    if (!area.valid(width,height)) area = {width/4, height/4, 3*width/4, 3*height/4, 1};
    // A small tap at a boundary still needs a full window of samples.
    int w = std::clamp(area.x1 - area.x0, 80, width) & ~3;
    int h = std::clamp(area.y1 - area.y0, 80, height) & ~3;
    int left = std::clamp((area.x0 + area.x1 - w)/2, 0, width - w) & ~3;
    int top = std::clamp((area.y0 + area.y1 - h)/2, 0, height - h) & ~3;
    int64_t energy = 0, sum = 0, disagreement = 0;
    int count = 0;
    for (int y = top; y <= top + h - 8; y += 4) {
        const auto *p = raw.data + y * raw.stride + left * 5 / 4;
        Green a = green(p, raw.stride);
        for (int x = 0; x <= w - 8; x += 4, p += 5) {
            Green b = green(p + 5, raw.stride);
            Green c = green(p + 4 * raw.stride, raw.stride);
            energy += edge(a, b, disagreement);
            energy += edge(a, c, disagreement);
            sum += a.a + a.b;
            ++count;
            a = b;
        }
    }
    // Uncorrelated green-plane noise can produce a spurious positive
    // maximum in a small tap window. Its cross-energy grows roughly as
    // sqrt(samples), while persistent edges grow as samples. Use the
    // squared difference of the two gradients as a local noise estimate.
    if (double(energy) * std::sqrt(double(count)) <= 3.0 * disagreement)
        energy = 0;
    // Normalize against exposure changes. A floor limits the influence of
    // read noise when the lens is obscured or the scene is very dark.
    float light = std::max(0.f, float(sum) / (2 * count) - 64.f);
    float denominator = std::max(64.f, light);
    return {std::max(0.f, float(energy) / count) / (denominator * denominator), light};
}

void Autofocus::reset(int far, int near)
{
    *this = {};
    lo = far;
    hi = near;
    best = lo;
}

void Autofocus::moved(int64_t now)
{
    // Ignore frames exposed before or during the move, including any that
    // have already reached the VFE queue. Includes a rolling shutter margin.
    ready = now + lens_settle_ns;
}

void Autofocus::begin(bool active, int current, int64_t timestamp)
{
    phase = Phase::waiting;
    began = timestamp;
    triggered = active;
    success = false;
    peak = 0;
    lowest = 1e9f;
    origin = best = current;
    changes = index = count = 0;
}

// Fit a parabola through the strongest sample and its two neighbours.
// The DAC intervals can differ by one step after rounding. Only interpolate
// between measured values and keep the best endpoint for a one-sided peak.
int Autofocus::refine() const
{
    Sample left{lo - 1, 0}, right{hi + 1, 0};
    for (int i = 0; i < count; ++i) {
        Sample s = samples[i];
        if (s.position < best && s.position > left.position) left = s;
        if (s.position > best && s.position < right.position) right = s;
    }
    if (left.position < lo || right.position > hi) return best;
    int u = best - left.position, v = right.position - best;
    float rise = (peak - left.score) / u, fall = (peak - right.score) / v;
    if (rise + fall <= 0) return best;
    float offset = (v * rise - u * fall) / (2 * (rise + fall));
    return std::clamp(best + int(std::round(offset)), left.position, right.position);
}

void Autofocus::complete(int64_t timestamp, Contrast c)
{
    phase = triggered ? Phase::locked : Phase::watching;
    lastScan = timestamp;
    reference = c.score;
    brightness = c.light;
    changes = 0;
}

FocusResult Autofocus::update(const FocusRequest &request, int current,
                              Contrast c, bool exposed, int64_t timestamp)
{
    if (hi <= lo || current < lo || current > hi) return {};
    FocusResult result{current, maxFocus * (current - lo) / (hi - lo),
                       FocusState::inactive, timestamp < ready};
    bool change = mode != request.mode, retarget = area != request.region;
    mode = request.mode;
    area = request.region;
    bool continuous = mode == FocusMode::picture || mode == FocusMode::video;
    if (mode == FocusMode::off) {
        phase = Phase::idle;
        float distance = std::isfinite(request.distance) ?
            std::clamp(request.distance, 0.f, maxFocus) : 0.f;
        result.target = lo + int(distance * (hi - lo) / maxFocus + 0.5f);
        result.moving |= current != result.target;
        return result;
    }

    if (change || request.trigger == Trigger::cancel) {
        phase = Phase::idle;
        triggered = success = false;
    } else if (retarget && phase == Phase::watching) {
        begin(false, current, timestamp);
    } else if (retarget && (phase == Phase::waiting || phase == Phase::coarse ||
                            phase == Phase::fine)) {
        // Discard scores from the old ROI. Changing regions repeatedly must
        // not move the original return position or extend the deadline.
        begin(triggered, origin, began);
    } else if (retarget && phase == Phase::returning && success) {
        // The peak is provisional until it has been confirmed at rest.
        // Contrast from another region cannot confirm the old subject.
        // Passive tracking can start afresh. For a pending trigger, wait
        // for the actuator to settle and return to the pre-scan setting.
        if (triggered)
            success = false;
        else
            begin(false, current, timestamp);
    }
    if (request.trigger == Trigger::start) {
        if (continuous && phase == Phase::idle) {
            // No passive result is available yet (camera3.h S4.5).
            success = false;
            phase = Phase::locked;
        } else if (mode == FocusMode::video) {
            // Video locks the current position without completing a scan.
            success = (phase == Phase::watching || phase == Phase::locked) && success;
            phase = Phase::locked;
        } else if (!continuous) {
            // Camera3 S4.5 has no START transition during ACTIVE_SCAN.
            if (phase == Phase::idle || phase == Phase::locked)
                begin(true, current, timestamp);
        } else if (phase == Phase::watching) {
            phase = Phase::locked;
        } else {
            triggered = true;
        }
    }
    if (continuous && phase == Phase::idle) begin(false, current, timestamp);

    // Do not hunt continually in static or covered scenes. Wait for several
    // stable frames before reacting to a loss of detail or a new subject.
    if (phase == Phase::watching && exposed &&
        timestamp - lastScan > (mode == FocusMode::video ? 3000000000LL : 1500000000LL)) {
        bool changed = c.score < reference * 0.55f ||
                       c.score > reference * 2.5f + 0.001f ||
                       std::abs(c.light - brightness) > 0.55f * brightness + 16;
        changes = changed ? changes + 1 : 0;
        if (changes >= (mode == FocusMode::video ? 10 : 5)) begin(false, current, timestamp);
    }

    constexpr float floor = 0.00045f;
    const bool settling = phase == Phase::returning;
    bool sample = !result.moving;
    if (phase == Phase::waiting && sample &&
        (exposed || timestamp - began > 300000000)) {
        // A strongly defocused subject can have no detectable edges at
        // the current position. Honour a single explicit AF sweep in good
        // light. Keep the lens still on dark or featureless passive input.
        if (c.light < 4.f || (!triggered && c.score < floor * 0.2f)) {
            phase = Phase::returning;
            result.target = origin;
        } else {
            phase = Phase::coarse;
            result.target = lo;
            sample = current == lo;
        }
    }

    int half = std::max(1, (hi - lo + steps) / (2 * steps));
    if ((phase == Phase::coarse || phase == Phase::fine) && sample) {
        if (count < steps + 3) samples[count++] = {current, c.score};
        if (c.score > peak) {
            peak = c.score;
            best = current;
        }
        lowest = std::min(lowest, c.score);
        if (phase == Phase::coarse) {
            if (++index <= steps) {
                result.target = lo + ((hi - lo) * index + steps/2) / steps;
            } else {
                phase = Phase::fine;
                coarsePeak = best;
                index = 0;
            }
        }
        if (phase == Phase::fine) {
            // Sample the two half-steps around the coarse maximum.
            int next = current;
            while (index < 2) {
                next = coarsePeak + (index++ == 0 ? half : -half);
                if (next > lo && next < hi && next != current) break;
                next = current;
            }
            if (next != current) {
                result.target = next;
            } else {
                success = peak >= floor && peak > lowest * 1.07f;
                // A featureless region must not send a previously focused
                // lens to infinity. Restore the position before this scan.
                result.target = success ? refine() : origin;
                phase = Phase::returning;
            }
        }
    }

    // Bound lock latency even if a client supplies frames very slowly.
    if ((phase == Phase::waiting || phase == Phase::coarse || phase == Phase::fine) &&
        timestamp - began >= 1350000000) {
        success = false;
        phase = Phase::returning;
        result.target = origin;
    }
    result.moving |= result.target != current;
    if (phase == Phase::returning && !result.moving && (!success || settling)) {
        // Check a fresh frame at the final position. A single sharp frame
        // from temporary motion or a disappearing subject is not a lock.
        if (c.light < 4.f || c.score < peak * 0.60f) success = false;
        if (!success) {
            result.target = origin;
            result.moving = current != origin;
        }
        if (!result.moving) complete(timestamp, c);
    }
    switch (phase) {
    case Phase::idle:
        break;
    case Phase::waiting: case Phase::coarse: case Phase::fine: case Phase::returning:
        result.state = triggered && !continuous ? FocusState::activeScan : FocusState::passiveScan;
        break;
    case Phase::watching:
        result.state = success ? FocusState::passiveFocused : FocusState::passiveUnfocused;
        break;
    case Phase::locked:
        result.state = success ? FocusState::locked : FocusState::failed;
        break;
    }
    return result;
}

} // namespace t733
