// SPDX-License-Identifier: GPL-2.0-only
#include "isp.h"
#include "encode.h"
#include <assert.h>
#include <initializer_list>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <jpeglib.h>

using namespace t733;
static constexpr unsigned pitch = width * 5 / 4 + 31;
static uint8_t raw[pitch * height];
static Isp processor;
static RawFrame input{raw, pitch, 0, 0, 0};
static uint8_t y[height][width + 3], c[height / 2][width + 3];
static uint8_t cb[height/2][width/2 + 7], cr[height/2][width/2 + 7];
static uint8_t rgb[height][width * 4 + 3], compressed[jpegCapacity(0)];

static void solid(int red, int green, int blue)
{
    memset(raw, 255, sizeof(raw));
    for (int row = 0; row < height; ++row) {
        int p[2] = {row & 1 ? green : red, row & 1 ? blue : green};
        uint8_t *d = raw + row * pitch;
        for (int x = 0; x < width; x += 4, d += 5) {
            d[4] = 0;
            for (int i = 0; i < 4; ++i) {
                d[i] = p[i & 1] >> 2;
                d[4] |= (p[i & 1] & 3) << (2*i);
            }
        }
    }
}

static void testJpeg(unsigned w, unsigned h)
{
    const auto *p = processor.scale(w, h);
    assert(p);
    constexpr Shot shot{0, 10000000, 100};
    assert(!jpeg(p, w, h, 85, 90, compressed, 24, shot));
    assert(!jpeg(p, w, h, 85, 45, compressed, sizeof(compressed), shot));
    size_t n = jpeg(p, w, h, 85, 270, compressed, sizeof(compressed), shot);
    assert(n > 300 && compressed[0] == 255 && compressed[1] == 216);
    assert(compressed[n-2] == 255 && compressed[n-1] == 217);
    assert(compressed[3] == 225 && !memcmp(compressed + 6, "Exif", 4) && compressed[30] == 8);
    jpeg_decompress_struct dec{};
    jpeg_error_mgr err;
    dec.err = jpeg_std_error(&err);
    jpeg_create_decompress(&dec);
    jpeg_mem_src(&dec, compressed, n);
    assert(jpeg_read_header(&dec, TRUE) == JPEG_HEADER_OK);
    assert(dec.image_width == w && dec.image_height == h);
    jpeg_start_decompress(&dec);
    while (dec.output_scanline < dec.output_height) {
        JSAMPROW ptr = rgb[dec.output_scanline];
        assert(jpeg_read_scanlines(&dec, &ptr, 1) == 1);
        for (unsigned x = 0; x < w; ++x) {
            assert(ptr[x*3] >= 250 && ptr[x*3 + 1] < 4 && ptr[x*3 + 2] < 4);
        }
    }
    jpeg_finish_decompress(&dec);
    jpeg_destroy_decompress(&dec);
}

static void testOutput(unsigned w, unsigned h)
{
    Yuv nv{y[0], c[0], c[0]+1, sizeof(y[0]), sizeof(c[0]), 2};
    Yuv planar{y[0], cb[0], cr[0], sizeof(y[0]), sizeof(cb[0]), 1};
    memset(y, 0xa6, sizeof(y));
    memset(c, 0xa6, sizeof(c));
    memset(rgb, 0xa6, sizeof(rgb));
    assert(processor.yuv(nv, w, h));
    assert(processor.yuv(planar, w, h));
    assert(processor.rgb(rgb[0], sizeof(rgb[0]), w, h, true));
    for (unsigned i = 0; i < h; ++i) {
        assert(y[i][w] == 0xa6 && rgb[i][4*w] == 0xa6);
        if (i < h / 2) assert(c[i][w] == 0xa6);
        for (unsigned j = 0; j < w; ++j) {
            assert(y[i][j] == 82);
            assert(c[i/2][j] == (j % 2 ? 240 : 90));
            assert(cb[i/2][j/2] == 90 && cr[i/2][j/2] == 240);
            assert(!memcmp(&rgb[i][j*4], "\x00\x00\xff\xff", 4));
        }
    }
    assert(!processor.yuv(nv, w-1, h));
    assert(!processor.yuv(nv, w, 0));
    assert(!processor.yuv(nv, 2048, h));
    nv.c_stride = w - 1;
    assert(!processor.yuv(nv, w, h));
    nv.c_stride = w;
    nv.y_stride = w - 1;
    assert(!processor.yuv(nv, w, h));
    testJpeg(w, h);
}

static void whiteBalance(unsigned sensor)
{
    processor.reset(sensor);
    const int limit = sensor ? 1992 : 5218;
    int lines = 600, gain = 0;
    auto sample = [&](bool ae, bool awb) {
        auto next = processor.measure(input, lines, gain, limit, ae, {}, Antibanding::off, awb);
        lines = next.exposure;
        gain = next.gain;
        return next;
    };
    solid(144, 224, 184);
    auto start = sample(true, true);
    assert(start.red == 1.6f && start.blue == 1.5f);
    auto warm = sample(true, false);
    assert(!warm.balanced && warm.settled && warm.red > start.red && warm.blue < start.blue);
    for (int i = 0; i < 12; ++i) warm = sample(true, false);
    assert(warm.balanced && warm.red > 1.95f && warm.blue < 1.36f);
    // Change both the brightness and colour. A mode switch, including a
    // suspend that clears pixel buffers, must retain locked colour gains.
    solid(360, 464, 204);
    processor.clear();
    for (auto mode : {Readout::full, Readout::binned}) {
        assert(processor.prepare(readout(sensor, mode), 0));
        for (int i = 0; i < 8; ++i) {
            auto held = sample(false, true);
            assert(held.red == warm.red && held.blue == warm.blue && held.balanced);
        }
    }
    assert(lines < 600);
    const int frozen = lines;
    auto cool = sample(true, false);
    assert(!cool.balanced && cool.settled && cool.red < warm.red && cool.blue > warm.blue);
    for (int i = 0; i < 45; ++i) cool = sample(true, false);
    assert(cool.balanced && cool.red < 1.40f && cool.blue > 2.75f && lines == frozen);
    processor.reset(sensor);
    auto fresh = sample(true, true);
    assert(fresh.red == start.red && fresh.blue == start.blue);
    printf("PASS AWB sensor=%u independent lock, suspend, reconfigure, resume and reset\n", sensor);
}

int main()
{
    whiteBalance(0);
    whiteBalance(1);
    processor.reset(0);
    solid(1023,64,64);
    processor.render(input);
    testOutput(1280,720);
    testOutput(640,480);
    testOutput(320,240);
    solid(64,64,64);
    processor.render(input);
    auto pix = processor.scale(width,height);
    assert(!pix[0].r && !pix[0].g && !pix[0].b);
    solid(65,65,65);
    processor.render(input);
    assert(pix[0].r && pix[0].g && pix[0].b);
    solid(1023,1023,1023);
    processor.render(input);
    assert(pix[width*height-1].r == 255 && pix[0].g == 255 && pix[1].b == 255);
    for (unsigned i = 0; i < 2; ++i) {
        processor.reset(i);
        int limit = i ? 1984 : 5218;
        Params p{};
        p.exposure = 600;
        for (int j = 0; j < 60; ++j) {
            int level = j < 30 ? 64 : 1023;
            solid(level,level,level);
            p = processor.measure(input,p.exposure,p.gain,limit);
            assert(p.exposure > 0 && p.exposure <= limit);
            assert(p.gain >= 0 && p.gain <= sensors[i].max_gain);
            if (i) assert(p.exposure % 4 == 0 && (p.gain < 4 || p.gain >= 8));
            if (j == 29) assert(p.iso > 2800 && p.exposure == limit);
        }
        assert(p.iso == 100 && p.exposure <= sensors[i].exposure_step);
    }
    processor.clear();
    puts("PASS RAW10, black level, gain, YUV plane extents, RGBX, JPEG and EXIF");
}
