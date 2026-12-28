// SPDX-License-Identifier: GPL-2.0-only
// Optional one-camera duration check. Only print monotonic deltas, after
// the stream has stopped, so log I/O cannot stall the producer or encoder.
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstdio>

namespace recording {
#ifdef T733_MINUTE_CAMERA
constexpr unsigned camera = T733_MINUTE_CAMERA;
static_assert(camera < 2);
constexpr unsigned frames = 1800;
#else
constexpr unsigned camera = 2; // both, in order
constexpr unsigned frames = 600;
#endif

template <typename Timing>
bool verify(unsigned id, const Timing (&samples)[frames], bool app, bool hardware,
            unsigned keys, unsigned fps)
{
    const unsigned expected = app ? (frames + 100) / 101 : frames / fps;
    if constexpr (camera < 2) {
        if (id != camera || !app || !hardware) return false;
        constexpr unsigned step = 300;
        static_assert(frames % step == 0);
        for (unsigned end = step; end <= frames; end += step) {
            // Include the interval from the previous block's last frame.
            const unsigned start = end == step ? 0 : end - step - 1;
            uint64_t low = UINT64_MAX, high = 0;
            for (unsigned i = start + 1; i < end; ++i) {
                if (samples[i].sensor <= samples[i - 1].sensor) return false;
                const uint64_t ns = samples[i].sensor - samples[i - 1].sensor;
                low = std::min(low, ns);
                high = std::max(high, ns);
            }
            printf("duration id=%u end=%u intervals=%u ns=%llu min_ns=%llu max_ns=%llu\n",
                   id, end, end - 1 - start,
                   (unsigned long long)(samples[end - 1].sensor - samples[start].sensor),
                   (unsigned long long)low, (unsigned long long)high);
        }
    }
    return hardware ? keys == expected : keys >= expected;
}
} // namespace recording
