// SPDX-License-Identifier: GPL-2.0-only
// Synthetic padded Bayer frames. No cameras, files or runtime service needed.
#include "encode.h"
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <jpeglib.h>
#include <vector>

using namespace t733;

// Reproduce preview.ts -> CameraDeviceDelegate -> Camera3AController.
// The bars are confined to the tapped, visible area. Sampling the full
// array at the same normalized coordinate only sees the flat border.
static void checkWideTap(Mode full, RawFrame view, uint8_t *storage, size_t bytes)
{
    const int visible = view.w * 9 / 16, top = (view.h - visible) / 2;
    const int cx = (full.w - 1) / 2, radius = int(0.06125 * full.h);
    for (double y : {0.05, 0.95}) {
        const int cy = int(y * (full.h - 1));
        const int target = top + int(y * (visible - 1));
        Region tap{cx - radius, std::max(0, cy - radius), cx + radius,
                   std::min(int(full.h) - 1, cy + radius), 1};
        memset(storage, 90, bytes);
        for (int j = target - 20; j < target + 20; ++j) {
            auto *row = storage + (view.data - storage) + j * view.stride;
            for (unsigned x = 0; x < view.w; x += 4)
                memset(row + x * 5 / 4, (x / 12) % 2 ? 190 : 80, 4);
        }
        auto old = tap.project(full, view);
        auto roi = tap.fromWidePreview(full).project(full, view);
        assert(old.y1 <= top || old.y0 >= top + visible);
        assert(roi.x0 == old.x0 && roi.x1 == old.x1 && roi.weight == tap.weight);
        assert(roi.y0 <= target - 20 && roi.y1 >= target + 20);
        assert(!Autofocus::measure(view, old).score);
        assert(Autofocus::measure(view, roi).score > 0.01f);
    }
    for (int row = 0; row < int(full.h); ++row) {
        Region one{0, row, 1, row + 1, 1000};
        auto roi = one.fromWidePreview(full);
        assert(roi.valid(full.w, full.h));
        assert(roi.y0 == int(full.h / 8) + row * 3 / 4);
        assert(roi.y1 == int(full.h / 8) + (row * 3 + 6) / 4);
    }
    assert(Region{}.fromWidePreview(full) == Region{});
    Region invalid{0, INT32_MIN, INT32_MAX, 1, 1001};
    assert(!invalid.fromWidePreview(full).valid());
    assert(!invalid.fromWidePreview({~0u,~0u,0,0}).valid());
}

static void exercise(unsigned id, Readout r)
{
    Mode geometry = readout(id,r), full = readout(id,Readout::full);
    const unsigned pitch = (geometry.w * 5 / 4 + 15) & ~15U;
    std::vector<uint8_t> storage(pitch * geometry.h, 0xff);
    // A red top, solid green middle, blue bottom. The binned rear has a
    // four-pixel unused border; leave it white to detect an incorrect inset.
    unsigned edge = !id && r == Readout::binned ? 4 : 0;
    for (unsigned y = edge; y < geometry.h - edge; ++y) {
        for (unsigned x = edge; x < geometry.w - edge; x += 4) {
            auto *p = storage.data() + y * pitch + x * 5 / 4;
            for (unsigned j = 0; j < 4; ++j) {
                unsigned channel = (y & 1) + (j & 1);
                unsigned band = y < geometry.h/10 ? 0 : y >= 9*geometry.h/10 ? 2 : 1;
                p[j] = channel == band ? 255 : 16;
            }
            p[4] = 0;
        }
    }

    RawFrame frame{storage.data(),pitch,0,0,0,geometry.w,geometry.h};
    assert(frame.valid());
    RawFrame view = frame.active();
    const unsigned div = r == Readout::binned ? 2 : 1;
    assert(view.w == full.w/div && view.h == full.h/div);
    auto focus = Region{int(full.w-1),int(full.h-1),int(full.w),int(full.h),1000};
    Region point = focus.project(full, view);
    assert(point.valid(view.w,view.h) && point.x0 == int(view.w-1) &&
           point.x1 == int(view.w) && point.y0 == int(view.h-1) && point.y1 == int(view.h));
    assert(!Region{}.project(full, view).valid());
    focus.x1++;
    assert(!focus.project(full,view).valid());
    assert(!Autofocus::measure(view,point).score);

    Isp isp;
    isp.reset(id);
    assert(!isp.prepare({}, 0));
    assert(!isp.prepare(geometry, size_t(geometry.w) * geometry.h + 1));
    assert(!isp.prepare({0xffffffff, 1944, 0, 0}, 0));
    assert(isp.prepare(geometry, r == Readout::full ? 1920*1080 : 1280*720));
    assert(!isp.scale(1280,720));
    auto before = isp.measure(view,600,0,1992,true,point);
    assert(before.exposure == 600 && before.settled);
    assert(isp.render(view));
    auto *p = isp.scale(view.w,view.h);
    assert(p && p[0].r == 255 && !p[0].b && !p[0].g);
    assert(p[view.w * view.h - 1].b == 255 && !p[view.w*view.h-1].r);
    const auto *center = isp.scale(1280,720);
    assert(center && center == isp.scale(1280,720));
    for (int j = 0; j < 1280*720; ++j)
        assert(center[j].g == 255 && !center[j].r && !center[j].b);
    assert(!isp.scale(view.w + 2,view.h));
    assert(!isp.scale(view.w,view.h + 2));
    assert(!isp.scale(0xffffffff,2));

    if (r == Readout::full) {
        std::vector<uint8_t> dst(jpegCapacity(id) + 2,0xcc);
        size_t size = jpeg(p, view.w, view.h, 100, id ? 90 : 270,
                           dst.data()+1, jpegCapacity(id), {unsigned(id), 10000000, 100});
        assert(size > 4096 && dst[0] == 0xcc && dst.back() == 0xcc);
        assert(dst[31] == (id ? 6 : 8));
        jpeg_decompress_struct jpegState{};
        jpeg_error_mgr error{};
        jpegState.err = jpeg_std_error(&error);
        jpeg_create_decompress(&jpegState);
        jpeg_mem_src(&jpegState, dst.data()+1, size);
        assert(jpeg_read_header(&jpegState,TRUE) == JPEG_HEADER_OK);
        assert(jpegState.image_width == view.w && jpegState.image_height == view.h);
        jpeg_start_decompress(&jpegState);
        std::vector<uint8_t> scanline(view.w*3);
        while (jpegState.output_scanline < view.h) {
            unsigned y = jpegState.output_scanline;
            JSAMPROW row = scanline.data();
            assert(jpeg_read_scanlines(&jpegState,&row,1) == 1);
            if (!y) assert(row[0] > 250 && row[1] < 4);
            if (y == view.h/2) assert(row[1] > 250 && row[2] < 4);
            if (y == view.h-1) assert(row[2] > 250 && row[0] < 4);
        }
        jpeg_finish_decompress(&jpegState);
        jpeg_destroy_decompress(&jpegState);
    }
    // The full and early-cropped paths must agree, even where the front
    // sensor's 16:9 area begins on an odd row. Vary every Bayer phase.
    uint32_t state = 1080;
    for (auto &v : storage) {
        state = state * 1664525u + 1013904223u;
        v = state >> 24;
    }
    unsigned w = r == Readout::full ? 1920 : 1280, h = w*9/16;
    assert(isp.render(view));
    auto *base = isp.scale(w,h);
    assert(base);
    std::vector<Color> expected(base,base+w*h);
    auto cropped = view.wide();
    assert(cropped.w == view.w && cropped.h < view.h &&
           cropped.h >= view.w*9/16 + 2 && cropped.h <= view.w*9/16 + 4);
    assert(cropped.data == view.data + (view.h-cropped.h)/2*view.stride);
    assert((view.h-cropped.h)%4 == 0);
    assert(isp.render(cropped));
    auto *result = isp.scale(w,h);
    assert(result && !memcmp(expected.data(),result,w*h*sizeof(Color)));
    RawFrame bad = view;
    bad.stride = bad.w * 5 / 4 - 1;
    assert(!isp.render(bad) && !isp.scale(320,240));
    bad = view;
    bad.h = 79;
    assert(!isp.render(bad) && !Autofocus::measure(bad,point).score);
    bad.w = ~0U;
    assert(!bad.valid());
    checkWideTap(full, view, storage.data(), storage.size());
    isp.clear();
    assert(!isp.scale(1280,720));
    isp.clear();
}

int main()
{
    for (unsigned id = 0; id < 2; ++id) {
        exercise(id,Readout::binned);
        exercise(id,Readout::full);
    }
    puts("PASS binned and full RAW10, exact 720p and 1080p crop, AF region, padding, JPEG, bounds and cleanup");
    puts("PASS Chromium 16:9 top and bottom focus targets and every active-array row on both sensors");
}
