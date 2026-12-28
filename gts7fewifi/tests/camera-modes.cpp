// SPDX-License-Identifier: GPL-2.0-only
// Test unscaled readouts without accessing a live image.
#include "capture.h"
#include <cstdio>
#include <cerrno>

using namespace t733;

static int run(unsigned id, Readout type)
{
    Capture camera;
    Mode m = readout(id,type);
    int64_t started = monotonic_ns();
    int ret = camera.start(id,true,type);
    int64_t first = 0, last = 0;
    unsigned stride = 0, prev = 0, drops = 0, n = 0;
    if (ret) {
        printf("mode %s %ux%u start=%d\n",sensors[id].name,m.w,m.h,ret);
        return ret;
    }
    for (n = 0; n < 24; ++n) {
        RawFrame frame{};
        if ((ret = camera.read(&frame))) break;
        if (!n) first = frame.timestamp;
        if (n && (prev+1 != frame.sequence || frame.timestamp <= last)) ++drops;
        prev = frame.sequence;
        last = frame.timestamp;
        stride = frame.stride;
        if (frame.w != m.w || frame.h != m.h || stride < m.w * 5 / 4) ret = -EIO;
        if (camera.release(frame)) ret = -EIO;
        if (ret) break;
    }
    int64_t shutdown = monotonic_ns();
    camera.stop();
    printf("mode %s %ux%u stride=%u exposure_max=%d frames=%u fps=%.3f drops=%u start_ms=%.1f stop_ms=%.1f rc=%d\n",
           sensors[id].name,m.w,m.h,stride,camera.max_exposure,n,
           n > 1 && last > first ? (n-1)*1.e9/(last-first) : 0.,drops,
           (first-started)/1.e6,(monotonic_ns()-shutdown)/1.e6,ret);
    return ret ? ret : drops ? -EIO : 0;
}

int main()
{
    setvbuf(stdout,nullptr,_IOLBF,0);
    int failed = 0;
    for (unsigned id = 0; id < 2; ++id) {
        failed |= run(id,Readout::binned);
        failed |= run(id,Readout::full);
        if (!id) failed |= run(id,Readout::crop1080);
        failed |= run(id,Readout::preview);
    }
    return failed ? 1 : 0;
}
