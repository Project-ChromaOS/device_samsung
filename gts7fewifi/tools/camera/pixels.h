// SPDX-License-Identifier: GPL-2.0-only
// ARM64 row operations. Keep the same fixed-point arithmetic as the scalar path.
#pragma once
#include "isp.h"
#include <algorithm>
#include <cstdint>
#if defined(__aarch64__) && !defined(T733_SCALAR)
#include <arm_neon.h>
#endif

namespace t733::pixels {
inline uint8_t luma(Color p)
{
    return 16 + ((66 * p.r + 129 * p.g + 25 * p.b + 128) >> 8);
}

inline void scalarYuv(const Color *a, const Color *b, uint8_t *uy, uint8_t *vy,
                      uint8_t *cb, uint8_t *cr, unsigned step, unsigned x, unsigned w)
{
    for (; x < w; x += 2) {
        uy[x] = luma(a[x]);
        uy[x+1] = luma(a[x+1]);
        vy[x] = luma(b[x]);
        vy[x+1] = luma(b[x+1]);
        int r = a[x].r + a[x+1].r + b[x].r + b[x+1].r;
        int g = a[x].g + a[x+1].g + b[x].g + b[x+1].g;
        int bl = a[x].b + a[x+1].b + b[x].b + b[x+1].b;
        cb[x/2 * step] = 128 + ((-38 * r - 74 * g + 112 * bl + 512) >> 10);
        cr[x/2 * step] = 128 + ((112 * r - 94 * g - 18 * bl + 512) >> 10);
    }
}

inline void scalarScale(const Color *a, const Color *b, Color *dst, unsigned width,
                        const unsigned *xs, unsigned fy, unsigned x, unsigned w)
{
    for (; x < w; ++x) {
        unsigned i = xs[x] >> 8, j = std::min(i + 1, width-1), fx = xs[x] & 255;
        auto interp = [=](int p, int q, int r, int s) -> uint8_t {
            unsigned u = p * (256 - fx) + q * fx;
            unsigned v = r * (256 - fx) + s * fx;
            return (u * (256 - fy) + v * fy + 32768) >> 16;
        };
        dst[x] = {interp(a[i].r, a[j].r, b[i].r, b[j].r),
                  interp(a[i].g, a[j].g, b[i].g, b[j].g),
                  interp(a[i].b, a[j].b, b[i].b, b[j].b)};
    }
}

#if defined(__aarch64__) && !defined(T733_SCALAR)
// Four 8-bit neighbours fit in 10 bits. Round just once, as in avg4.
inline uint8x16_t average4(uint8x16_t a, uint8x16_t b, uint8x16_t c, uint8x16_t d)
{
    auto sum = [](uint8x8_t p, uint8x8_t q, uint8x8_t r, uint8x8_t s) {
        return vrshrn_n_u16(vaddq_u16(vaddl_u8(p, q), vaddl_u8(r, s)), 2);
    };
    return vcombine_u8(sum(vget_low_u8(a), vget_low_u8(b), vget_low_u8(c), vget_low_u8(d)),
                       sum(vget_high_u8(a), vget_high_u8(b), vget_high_u8(c), vget_high_u8(d)));
}

inline void interleave(Color *dst, uint8x16_t r0, uint8x16_t g0, uint8x16_t b0,
                       uint8x16_t r1, uint8x16_t g1, uint8x16_t b1)
{
    vst3q_u8(reinterpret_cast<uint8_t *>(dst), uint8x16x3_t{{
        vzip1q_u8(r0,r1), vzip1q_u8(g0,g1), vzip1q_u8(b0,b1)}});
    vst3q_u8(reinterpret_cast<uint8_t *>(dst+16), uint8x16x3_t{{
        vzip2q_u8(r0,r1), vzip2q_u8(g0,g1), vzip2q_u8(b0,b1)}});
}

// Each four-row group has a mirrored sample on either side. Split into
// even and odd columns. Keep the two green phases separate.
inline void demosaic32(const uint8_t *a, const uint8_t *b, const uint8_t *c, const uint8_t *d,
                       Color *u, Color *v)
{
    const auto al = vld2q_u8(a-1), ac = vld2q_u8(a);
    const auto bl = vld2q_u8(b-1), br = vld2q_u8(b+1);
    const auto cl = vld2q_u8(c-1), cr = vld2q_u8(c+1);
    const auto dc = vld2q_u8(d), dr = vld2q_u8(d+1);
    const auto red = bl.val[1], green1 = br.val[0], green2 = cl.val[1], blue = cr.val[0];
    interleave(u, red, average4(ac.val[0], green2, bl.val[0], green1),
               average4(al.val[0], ac.val[1], cl.val[0], blue),
               vrhaddq_u8(red, br.val[1]), green1, vrhaddq_u8(ac.val[1], blue));
    interleave(v, vrhaddq_u8(red, dc.val[0]), green2, vrhaddq_u8(cl.val[0], blue),
               average4(red, br.val[1], dc.val[0], dr.val[1]),
               average4(green2, cr.val[1], green1, dc.val[1]), blue);
}


inline uint8x8_t luma8(uint8x8_t r, uint8x8_t g, uint8x8_t b)
{
    auto y = vmull_u8(r, vdup_n_u8(66));
    y = vmlal_u8(y, g, vdup_n_u8(129));
    y = vmlal_u8(y, b, vdup_n_u8(25));
    return vadd_u8(vrshrn_n_u16(y,8), vdup_n_u8(16));
}

inline uint8x16_t luma16(uint8x16x3_t rgb)
{
    return vcombine_u8(
        luma8(vget_low_u8(rgb.val[0]), vget_low_u8(rgb.val[1]), vget_low_u8(rgb.val[2])),
        luma8(vget_high_u8(rgb.val[0]), vget_high_u8(rgb.val[1]), vget_high_u8(rgb.val[2])));
}

inline uint8x8_t chroma(int16x8_t r, int16x8_t g, int16x8_t b, int rr, int gg, int bb)
{
    auto half = [=](int16x4_t u, int16x4_t v, int16x4_t w) {
        auto c = vmull_n_s16(u, rr);
        c = vmlal_n_s16(c, v, gg);
        c = vmlal_n_s16(c, w, bb);
        return vrshrn_n_s32(c,10);
    };
    auto val = vcombine_s16(half(vget_low_s16(r), vget_low_s16(g), vget_low_s16(b)),
                            half(vget_high_s16(r), vget_high_s16(g), vget_high_s16(b)));
    return vadd_u8(vreinterpret_u8_s8(vmovn_s16(val)), vdup_n_u8(128));
}

struct ScaleBlock {
    unsigned base;
    uint8x8_t left, right, weight;
};

// Eight bilinear outputs fit in 16 input pixels at up to 2:1 and in 32 at
// up to 4:1. Move the last load inwards to avoid reading past the row.
inline bool prepare(ScaleBlock *blocks, const unsigned *xs, unsigned width, unsigned w,
                    unsigned window = 16)
{
    if (width < window || w < 8) return false;
    for (unsigned x = 0; x+8 <= w; x += 8) {
        auto &block = blocks[x/8];
        block.base = std::min(xs[x] >> 8, width - window);
        uint8_t left[8], right[8], weight[8];
        for (int lane = 0; lane < 8; ++lane) {
            unsigned xx = xs[x+lane], i = xx >> 8, j = std::min(i+1, width-1);
            if (j - block.base >= window) return false;
            left[lane] = i - block.base;
            right[lane] = j - block.base;
            weight[lane] = xx & 255;
        }
        block.left = vld1_u8(left);
        block.right = vld1_u8(right);
        block.weight = vld1_u8(weight);
    }
    return true;
}

inline uint8x8_t lookup(uint8x16_t table, uint8x8_t indices) { return vqtbl1_u8(table,indices); }
inline uint8x8_t lookup(uint8x16x2_t table, uint8x8_t indices) { return vqtbl2_u8(table,indices); }

template<typename Table>
inline uint8x8_t interpolate(Table a, Table b, const ScaleBlock &block, unsigned fy)
{
    auto horiz = [&](Table row) {
        auto p = lookup(row, block.left);
        auto q = lookup(row, block.right);
        auto val = vmlsl_u8(vshll_n_u8(p,8), p, block.weight);
        return vmlal_u8(val, q, block.weight);
    };
    auto vert = [=](uint16x4_t top, uint16x4_t bottom) {
        auto val = vmlsl_n_u16(vshll_n_u16(top,8), top, fy);
        return vrshrn_n_u32(vmlal_n_u16(val, bottom, fy),16);
    };
    auto u = horiz(a), v = horiz(b);
    return vmovn_u16(vcombine_u16(vert(vget_low_u16(u), vget_low_u16(v)),
                                  vert(vget_high_u16(u), vget_high_u16(v))));
}

inline void scale8(const Color *a, const Color *b, Color *dst, const ScaleBlock &block, unsigned fy)
{
    auto u = vld3q_u8(reinterpret_cast<const uint8_t *>(a + block.base));
    auto v = vld3q_u8(reinterpret_cast<const uint8_t *>(b + block.base));
    uint8x8x3_t rgb;
    for (int c = 0; c < 3; ++c)
        rgb.val[c] = interpolate(u.val[c], v.val[c], block, fy);
    vst3_u8(reinterpret_cast<uint8_t *>(dst), rgb);
}

inline void reduce8(const Color *a, const Color *b, Color *dst, const ScaleBlock &block, unsigned fy)
{
    auto u = vld3q_u8(reinterpret_cast<const uint8_t *>(a + block.base));
    auto v = vld3q_u8(reinterpret_cast<const uint8_t *>(b + block.base));
    auto r = vld3q_u8(reinterpret_cast<const uint8_t *>(a + block.base + 16));
    auto s = vld3q_u8(reinterpret_cast<const uint8_t *>(b + block.base + 16));
    uint8x8x3_t rgb;
    for (int c = 0; c < 3; ++c)
        rgb.val[c] = interpolate(uint8x16x2_t{{u.val[c],r.val[c]}},
                                 uint8x16x2_t{{v.val[c],s.val[c]}},block,fy);
    vst3_u8(reinterpret_cast<uint8_t *>(dst), rgb);
}
#endif

// The four input rows include mirrors at columns -1 and width.
// Their order is GB, RG, GB, RG. Write RGB for the two centre rows.
inline void scalarDemosaic(const uint8_t *a, const uint8_t *b, const uint8_t *c, const uint8_t *d,
                           Color *u, Color *v, int width)
{
    auto avg2 = [](int a, int b) -> uint8_t { return (a + b + 1) >> 1; };
    auto avg4 = [](int a, int b, int c, int d) -> uint8_t { return (a + b + c + d + 2) >> 2; };
    for (int x = 0; x < width; x += 2) {
        u[x] = {b[x], avg4(a[x], c[x], b[x-1], b[x+1]),
                avg4(a[x-1], a[x+1], c[x-1], c[x+1])};
        u[x+1] = {avg2(b[x], b[x+2]), b[x+1], avg2(a[x+1], c[x+1])};
        v[x] = {avg2(b[x], d[x]), c[x], avg2(c[x-1], c[x+1])};
        v[x+1] = {avg4(b[x], b[x+2], d[x], d[x+2]),
                  avg4(c[x], c[x+2], b[x+1], d[x+1]), c[x+1]};
    }
}

inline void demosaic(const uint8_t *a, const uint8_t *b, const uint8_t *c, const uint8_t *d,
                     Color *u, Color *v, int width)
{
#if defined(__aarch64__) && !defined(T733_SCALAR)
    // Overlap the last block if needed. An even width preserves Bayer
    // phase and limits reads at both ends to the mirrored samples.
    if (width >= 32) {
        for (int offset = 0; offset < width; offset += 32) {
            int x = std::min(offset, width-32);
            demosaic32(a+x, b+x, c+x, d+x, u+x, v+x);
        }
        return;
    }
#endif
    scalarDemosaic(a, b, c, d, u, v, width);
}

inline void yuv(const Color *a, const Color *b, uint8_t *uy, uint8_t *vy,
                uint8_t *cb, uint8_t *cr, unsigned step, unsigned w)
{
    unsigned x = 0;
#if defined(__aarch64__) && !defined(T733_SCALAR)
    const bool uv = cr == cb + 1, vu = cb == cr + 1;
    if (step == 1 || uv || vu) {
        for (; x+16 <= w; x += 16) {
            auto p = vld3q_u8(reinterpret_cast<const uint8_t *>(a+x));
            auto q = vld3q_u8(reinterpret_cast<const uint8_t *>(b+x));
            vst1q_u8(uy+x, luma16(p));
            vst1q_u8(vy+x, luma16(q));
            auto sum = [&](int c) {
                return vreinterpretq_s16_u16(vpadalq_u8(vpaddlq_u8(p.val[c]), q.val[c]));
            };
            auto r = sum(0), g = sum(1), bl = sum(2);
            auto u = chroma(r,g,bl,-38,-74,112);
            auto v = chroma(r,g,bl,112,-94,-18);
            if (step == 1) {
                vst1_u8(cb+x/2,u);
                vst1_u8(cr+x/2,v);
            } else if (uv) {
                vst2_u8(cb+x, uint8x8x2_t{{u,v}});
            } else {
                vst2_u8(cr+x, uint8x8x2_t{{v,u}});
            }
        }
    }
#endif
    scalarYuv(a,b,uy,vy,cb,cr,step,x,w);
}
} // namespace t733::pixels
