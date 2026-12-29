// SPDX-License-Identifier: GPL-2.0-only
// Independent checks of a Camera3 JPEG and its embedded thumbnail in memory.
// Only test-pattern frames are accepted by the caller.
#pragma once
#include "encode.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <jpeglib.h>

namespace t733::checkjpeg {
struct Directory {
    const uint8_t *p;
    size_t size;
    static unsigned u16(const uint8_t *v) { return unsigned(v[0]) | unsigned(v[1]) << 8; }
    static unsigned u32(const uint8_t *v) { return u16(v) | (u16(v+2) << 16); }

    bool valid(unsigned offset) const
    {
        if (offset < 8 || offset >= size || size-offset < 6 || offset % 2) return false;
        unsigned n = u16(p+offset);
        if (!n || n > (size-offset-6)/12) return false;
        for (unsigned i = 1; i < n; ++i)
            if (u16(p+offset+2+i*12) <= u16(p+offset+2+(i-1)*12)) return false;
        return true;
    }
    unsigned next(unsigned offset) const { return u32(p+offset+2+12*u16(p+offset)); }
    unsigned find(unsigned dir, unsigned tag, unsigned type) const
    {
        for (unsigned i = 0; i < u16(p+dir); ++i) {
            auto *v = p+dir+2+i*12;
            if (u16(v) == tag && u16(v+2) == type && u32(v+4) == 1) return u32(v+8);
        }
        return 0;
    }
    bool fraction(unsigned dir,unsigned tag,unsigned num,unsigned den) const
    {
        unsigned offset = find(dir,tag,5);
        return offset >= 8 && offset < size && size-offset >= 8 &&
               u32(p+offset) == num && u32(p+offset+4) == den;
    }
};

inline bool verify(const uint8_t *raw, size_t size, unsigned w, unsigned h, unsigned orientation,
                   int sensor, int64_t exposure, unsigned iso, Thumbnail thumb, unsigned *length)
{
    *length = 0;
    if (size < 40 || raw[2] != 255 || raw[3] != 225 || memcmp(raw+6,"Exif\0\0II*\0",10))
        return false;
    unsigned total = (unsigned(raw[4])<<8) + raw[5];
    if (total < 16 || total+4 >= size) return false;
    Directory d{raw+12,total-8};
    unsigned main = d.u32(raw+16);
    if (!d.valid(main) || d.find(main,0x112,3) != orientation || d.find(main,0x8825,4))
        return false;
    unsigned exif = d.find(main,0x8769,4);
    if (!d.valid(exif) || d.next(exif) || d.find(exif,0xa002,4) != w ||
        d.find(exif,0xa003,4) != h || d.find(exif,0x8827,3) != iso ||
        !d.fraction(exif,0x829a,exposure,1000000000) ||
        !d.fraction(exif,0x829d,sensor ? 22 : 19,10) ||
        !d.fraction(exif,0x920a,sensor ? 212 : 291,100)) return false;
    unsigned second = d.next(main);
    if (!thumb.w) return !second && !thumb.h;
    if (!d.valid(second) || d.next(second) || d.find(second,0x103,3) != 6 ||
        d.find(second,0x112,3) != orientation) return false;
    unsigned start = d.find(second,0x201,4), bytes = d.find(second,0x202,4);
    if (start <= second || start >= d.size || bytes <= 200 || bytes != d.size-start ||
        d.p[start] != 0xff || d.p[start+1] != 0xd8 || d.p[d.size-2] != 0xff ||
        d.p[d.size-1] != 0xd9) return false;
    jpeg_decompress_struct dec{};
    jpeg_error_mgr err{};
    dec.err = jpeg_std_error(&err);
    jpeg_create_decompress(&dec);
    jpeg_mem_src(&dec,d.p+start,bytes);
    int expected = std::clamp((16*jpeg_quality_scaling(thumb.quality)+50)/100,1,255);
    bool ok = jpeg_read_header(&dec, TRUE) == JPEG_HEADER_OK &&
              int(dec.image_width) == thumb.w && int(dec.image_height) == thumb.h &&
              dec.image_width <= 160 && dec.quant_tbl_ptrs[0] &&
              dec.quant_tbl_ptrs[0]->quantval[0] == expected &&
              jpeg_start_decompress(&dec) && dec.output_components == 3;
    unsigned char row[160*3];
    while (ok && dec.output_scanline < dec.output_height) {
        JSAMPROW line = row;
        ok = jpeg_read_scanlines(&dec,&line,1) == 1;
    }
    ok = ok && jpeg_finish_decompress(&dec) && !err.num_warnings;
    jpeg_destroy_decompress(&dec);
    if (ok) *length = bytes;
    return ok;
}
} // namespace t733::checkjpeg
