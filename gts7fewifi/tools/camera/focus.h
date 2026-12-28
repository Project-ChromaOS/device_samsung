// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "capture.h"

namespace t733 {

// One active-array region as defined by Camera3. A zero weight means default.
struct Region {
    int32_t x0 = 0, y0 = 0, x1 = 0, y1 = 0, weight = 0;
    bool operator==(const Region &) const = default;
    bool valid(int w = max_width, int h = max_height) const;
    Region fromWidePreview(Mode active) const;
    Region project(Mode active, const RawFrame &frame) const;
};

enum class FocusMode : uint8_t { off, automatic, macro, video, picture };
enum class Trigger : uint8_t { idle, start, cancel };
enum class FocusState : uint8_t {
    inactive, passiveScan, passiveFocused, activeScan, locked, failed, passiveUnfocused
};

// Samsung lists a nominal 0.1 metre minimum object distance for the rear
// module. Expose uncalibrated units, not a measured depth estimate.
constexpr float maxFocus = 10.f;

struct FocusRequest {
    FocusMode mode = FocusMode::off;
    Trigger trigger = Trigger::idle;
    float distance = 0;
    Region region{};
};

struct Contrast {
    float score, light;
};

struct FocusResult {
    int target = 0;
    float distance = 0;
    FocusState state = FocusState::inactive;
    bool moving = false;
};

class Autofocus {
public:
    static Contrast measure(const RawFrame &, Region);
    void reset(int far, int near);
    FocusResult update(const FocusRequest &, int current, Contrast, bool exposed,
                       int64_t timestamp);
    void moved(int64_t now);
private:
    enum class Phase { idle, waiting, coarse, fine, returning, watching, locked };
    int lo = 0, hi = 0, index = 0, best = 0, coarsePeak = 0;
    int changes = 0, origin = 0;
    static constexpr int steps = 6;
    struct Sample { int position; float score; };
    Sample samples[steps + 3]{};
    int count = 0;
    int64_t ready = 0, began = 0, lastScan = 0;
    float peak = 0, lowest = 0, reference = 0, brightness = 0;
    bool triggered = false, success = false;
    Region area{};
    FocusMode mode = FocusMode::off;
    Phase phase = Phase::idle;
    void begin(bool active, int current, int64_t timestamp);
    int refine() const;
    void complete(int64_t timestamp, Contrast c);
};
} // namespace t733
