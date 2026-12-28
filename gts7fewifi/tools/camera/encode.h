// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "isp.h"

namespace t733 {
// Nominal lens specifications, in hundredths of a mm and tenths of an
// f-number. Keep Camera3 results and EXIF rationals on the same numbers.
constexpr unsigned focal100[] = {291, 212};
constexpr unsigned aperture10[] = {19, 22};

constexpr int32_t thumbnail_sizes[] = {0, 0, 160, 90, 160, 120};
struct Thumbnail {
    int32_t w = 0, h = 0;
    uint8_t quality = 90;
    constexpr bool supported() const
    {
        for (unsigned i = 0; i < sizeof(thumbnail_sizes)/sizeof(int32_t); i += 2)
            if (w == thumbnail_sizes[i] && h == thumbnail_sizes[i+1]) return true;
        return false;
    }
};
struct Shot {
    unsigned sensor;
    int64_t exposure_ns;
    int iso;
};

constexpr int jpegCapacity(unsigned sensor)
{
    const Mode full = readout(sensor, Readout::full);
    // Size of the single R8 row allocated by Chromium, including its footer.
    return (2 * full.w * full.h + 65536 + 4095) & ~4095u;
}
size_t jpeg(const Color *pixels, unsigned w, unsigned h, int quality,
            int degrees, uint8_t *out, size_t capacity, Shot shot, Thumbnail thumb = {});
} // namespace t733
