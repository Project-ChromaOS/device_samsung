// SPDX-License-Identifier: GPL-2.0-only
// Force a high-entropy colour pattern through both JPEG coding paths.
// No camera access or files. Also built against the FydeOS ARM64 libraries.
#include "check-jpeg.h"
#include <cassert>
#include <cstdlib>
#ifdef T733_CAMERA_SANDBOX
#include "camera-sandbox.h"
#include <time.h>
#endif

using namespace t733;

namespace {
void compare(const uint8_t *a, size_t alen, const uint8_t *b, size_t blen,
             unsigned w, unsigned h, int q)
{
    jpeg_decompress_struct dec[2]{};
    jpeg_error_mgr errors[2]{};
    for (unsigned i = 0; i < 2; ++i) {
        auto *d = &dec[i];
        d->err = jpeg_std_error(&errors[i]);
        jpeg_create_decompress(d);
        jpeg_mem_src(d, i ? b : a, i ? blen : alen);
        assert(jpeg_read_header(d,TRUE) == JPEG_HEADER_OK);
        assert(d->image_width == w && d->image_height == h);
        assert(d->quant_tbl_ptrs[0] && d->quant_tbl_ptrs[1]);
        int scale = jpeg_quality_scaling(q);
        assert(d->quant_tbl_ptrs[0]->quantval[0] == std::clamp((16*scale+50)/100,1,255));
        assert(jpeg_start_decompress(d) && d->output_components == 3);
    }
    for (int i = 0; i < 2; ++i) {
        auto *table = dec[0].quant_tbl_ptrs[i]->quantval;
        assert(!memcmp(table,dec[1].quant_tbl_ptrs[i]->quantval,64*sizeof(*table)));
    }
    unsigned char row[2][max_width*3];
    for (unsigned y = 0; y < h; ++y) {
        for (int i = 0; i < 2; ++i) {
            JSAMPROW ptr = row[i];
            assert(jpeg_read_scanlines(&dec[i],&ptr,1) == 1);
        }
        assert(!memcmp(row[0], row[1], w*3));
    }
    for (int i = 0; i < 2; ++i) {
        assert(jpeg_finish_decompress(&dec[i]) && !errors[i].num_warnings);
        jpeg_destroy_decompress(&dec[i]);
    }
}

void exercise(unsigned id, unsigned w, unsigned h, int quality)
{
    auto full = readout(id,Readout::full);
    const unsigned min_row = 262152;
    const unsigned cap = unsigned(float(w*h)/(full.w*full.h)*(jpegCapacity(id)-min_row)+min_row)-8;
    const unsigned large = w*h*3+65536;
    auto *a = static_cast<uint8_t *>(malloc(large));
    auto *b = static_cast<uint8_t *>(malloc(cap+9));
    auto *pixels = static_cast<Color *>(malloc(w*h*sizeof(Color)));
    assert(a && b && pixels);
    uint32_t state = 733;
    auto sample = [&]() {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        return uint8_t((state & 1) * 255);
    };
    for (unsigned j = 0; j < w*h; ++j) pixels[j] = {sample(),sample(),sample()};
    memset(b, 0xe5, cap+9);
    const Shot shot{id,12345678,640};
    const Thumbnail thumb{160, w*9 == h*16 ? 90 : 120, 100};
    auto baseline = jpeg(pixels,w,h,quality,90,a,large,shot,thumb);
#ifdef T733_CAMERA_SANDBOX
    timespec begin{}, end{};
    assert(!clock_gettime(CLOCK_MONOTONIC,&begin));
#endif
    auto smaller = jpeg(pixels,w,h,quality,90,b+1,cap,shot,thumb);
#ifdef T733_CAMERA_SANDBOX
    assert(!clock_gettime(CLOCK_MONOTONIC,&end));
    printf("JPEG retry camera=%u %ux%u q=%d elapsed_ms=%.2f\n",id,w,h,quality,
           (end.tv_sec-begin.tv_sec)*1000.0+(end.tv_nsec-begin.tv_nsec)*1e-6);
#endif
    assert(baseline > cap && smaller > 200 && smaller < cap);
    assert(b[0] == 0xe5);
    for (unsigned j = 0; j < 8; ++j) assert(b[cap+1+j] == 0xe5);
    for (unsigned j = smaller; j < cap; ++j) assert(b[1+j] == 0);
    unsigned length = 0;
    assert(checkjpeg::verify(b+1,smaller,w,h,6,id,shot.exposure_ns,shot.iso,thumb,&length));
    size_t header = 4 + (unsigned(a[4])<<8) + a[5];
    assert(header < smaller && !memcmp(a,b+1,header));
    compare(a,baseline,b+1,smaller,w,h,quality);
    printf("PASS JPEG camera=%u %ux%u q=%d default=%zu capacity=%u optimized=%zu "
           "identical EXIF, quantizers and decoded pixels\n",id,w,h,quality,baseline,cap,smaller);
    free(a);
    free(b);
    free(pixels);
}
} // namespace

int main()
{
#ifdef T733_CAMERA_SANDBOX
    if (!cameraSandbox()) return 1;
#endif
    for (unsigned id : {0,1}) {
        auto mode = readout(id, Readout::full);
        for (int quality : {99,100}) {
            exercise(id,mode.w,mode.h,quality);
            exercise(id,1920,1080,quality);
        }
        exercise(id,1280,960,100);
    }
}
