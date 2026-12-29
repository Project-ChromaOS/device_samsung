// SPDX-License-Identifier: GPL-2.0-only
// Exercise the exact production graph. Only statistics leave this process.
#include "capture.h"
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

using namespace t733;

static int sample(const uint8_t *row, int x)
{
    const uint8_t *p = row + x / 4 * 5;
    return (p[x % 4] << 2) | ((p[4] >> (x % 4 * 2)) & 3);
}

static void stats(const RawFrame &f, bool bars)
{
    unsigned sums[4]{}, min[4]{1023,1023,1023,1023}, max[4]{};
    for (int y = 0; y < height; ++y) {
        const uint8_t *p = f.data + y * f.stride;
        for (int x = 0; x < width; ++x) {
            int i = (y % 2) * 2 + x % 2;
            unsigned v = sample(p, x);
            sums[i] += v;
            if (v < min[i]) min[i] = v;
            if (v > max[i]) max[i] = v;
        }
    }
    printf("frame %u phase mean/min/max", f.sequence);
    for (int i = 0; i < 4; ++i)
        printf(" %u/%u/%u", sums[i] / (width * height / 4), min[i], max[i]);
    puts("");
    if (!bars) return;
    // Read the sensor's generated pattern only, never print real image pixels.
    printf("test bar means");
    for (int b = 0; b < 8; b++) {
        unsigned sum[4]{};
        for (int y = 0; y < height; y++)
            for (int x = b * width / 8; x < (b+1) * width / 8; x++)
                sum[y % 2 * 2 + x % 2] += sample(f.data + y * f.stride, x);
        printf(" [");
        for (int i = 0; i < 4; i++)
            printf("%s%u", i ? "," : "", sum[i] / (width * height / 32));
        printf("]");
    }
    puts("");
}

static int run(int id, bool bars)
{
    Capture cap;
    int ret = cap.start(id, bars);
    printf("start %s pattern=%d ret=%d lines=%d max=%d gain=%d\n", sensors[id].name,
           bars, ret, cap.exposure, cap.max_exposure, cap.gain);
    if (ret) return ret;
    int64_t first = 0, last = 0;
    unsigned prev = 0;
    const int n = bars ? 32 : 15;
    for (int i = 0; i < n; ++i) {
        RawFrame f;
        ret = cap.read(&f);
        if (ret) break;
        if (!i) printf("stride=%u age=%" PRId64 "us\n", f.stride, (monotonic_ns() - f.timestamp) / 1000);
        if (i && (f.sequence != prev + 1 || f.timestamp <= last)) {
            printf("discontinuity %u=>%u interval=%" PRId64 "us\n", prev, f.sequence,
                   (f.timestamp - last) / 1000);
        }
        if (i == 1) first = f.timestamp;
        last = f.timestamp;
        prev = f.sequence;
        if (i == 4 || (!bars && i % 5 == 4)) stats(f, bars);
        ret = cap.release(f);
        if (ret) break;
        if (i == 4 || i == 9) ret = cap.setExposure(i == 4 ? cap.max_exposure : 4,
                                                   i == 4 ? (id ? 8 : 512) : 0);
        if (ret) break;
    }
    cap.stop();
    if (!ret && last > first)
        printf("result %s bars=%d frames=%d interval=%" PRId64 "ns fps=%.3f\n",
               sensors[id].name, bars, n, (last - first) / (n-2),
               1e9 * (n - 2) / (last - first));
    else printf("failed %d\n", ret);
    return ret;
}

int main(int argc, char **argv)
{
    alarm(25);
    setvbuf(stdout, nullptr, _IOLBF, 0);
    int mask = Capture::detect();
    printf("device mask=%d\n", mask);
    if (mask != 3) return 2;
    int failed = run(0, true);
    failed |= run(1, true);
    failed |= run(0, true);
    if (!failed && argc == 2 && !strcmp(argv[1], "--exposure-stats")) {
        failed |= run(0, false);
        failed |= run(1, false);
    }
    return failed ? 3 : 0;
}
