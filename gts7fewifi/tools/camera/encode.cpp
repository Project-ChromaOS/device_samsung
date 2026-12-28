// SPDX-License-Identifier: GPL-2.0-only
#include "encode.h"
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <jpeglib.h>

namespace t733 {
namespace {
struct Encoder {
    jpeg_compress_struct state;
    jpeg_error_mgr err;
    jpeg_destination_mgr dest;
    jmp_buf fault;
    bool full;
};

static void fail(j_common_ptr c)
{
    longjmp(static_cast<Encoder *>(c->client_data)->fault, 1);
}

// setjmp and libjpeg's error path live in this leaf function. Ownership of
// the image and optional APP1 marker stays with the caller even on failure.
size_t compressOnce(const Color *pixels, unsigned w, unsigned h, int quality,
                    uint8_t *out, size_t capacity, const uint8_t *app1, unsigned length,
                    bool optimize, bool &full)
{
    full = false;
    auto *enc = static_cast<Encoder *>(calloc(1, sizeof(Encoder)));
    if (!enc) return 0;
    auto *c = &enc->state;
    c->client_data = enc;
    c->err = jpeg_std_error(&enc->err);
    enc->err.error_exit = fail;
    if (setjmp(enc->fault)) {
        full = enc->full;
        jpeg_destroy_compress(c);
        free(enc);
        return 0;
    }

    jpeg_create_compress(c);
    c->dest = &enc->dest;
    c->dest->next_output_byte = out;
    c->dest->free_in_buffer = capacity;
    c->dest->init_destination = [](j_compress_ptr) {};
    c->dest->empty_output_buffer = [](j_compress_ptr ptr) -> boolean {
        static_cast<Encoder *>(ptr->client_data)->full = true;
        fail(reinterpret_cast<j_common_ptr>(ptr));
        return FALSE;
    };
    c->dest->term_destination = [](j_compress_ptr) {};
    c->image_width = w;
    c->image_height = h;
    c->input_components = 3;
    c->in_color_space = JCS_RGB;
    jpeg_set_defaults(c);
    jpeg_set_quality(c, quality, TRUE);
    c->optimize_coding = optimize;
    c->write_JFIF_header = FALSE;
    jpeg_start_compress(c, TRUE);

    if (length) jpeg_write_marker(c, JPEG_APP0 + 1, app1, length);
    while (c->next_scanline < h) {
        JSAMPROW row = reinterpret_cast<JSAMPROW>(const_cast<Color *>(pixels + c->next_scanline * w));
        jpeg_write_scanlines(c, &row, 1);
    }
    jpeg_finish_compress(c);
    size_t bytes = capacity - enc->dest.free_in_buffer;
    jpeg_destroy_compress(c);
    free(enc);
    return bytes;
}

size_t compress(const Color *pixels, unsigned w, unsigned h, int quality,
                uint8_t *out, size_t capacity, const uint8_t *app1, unsigned length)
{
    bool full;
    size_t bytes = compressOnce(pixels, w, h, quality, out, capacity, app1, length, false, full);
    if (!full) return bytes;
    // At quality 99–100 high-frequency chroma can exceed the logical BLOB
    // row even with 4:2:0. Retry only a full destination, using optimized
    // Huffman tables. The quantizers, coefficients and EXIF stay identical.
    // Avoid paying the memory and extra pass for ordinary photos.
    if (capacity > length + 200)
        bytes = compressOnce(pixels, w, h, quality, out, capacity, app1, length, true, full);
    explicit_bzero(out + bytes, capacity - bytes);
    return bytes;
}

// APP1 has a 16-bit length that includes the two length bytes. The six-byte
// signature precedes TIFF. Every offset below is relative to the TIFF header.
constexpr unsigned limit = 65533, signature = 6;
constexpr unsigned directory(unsigned n) { return 2 + 12*n + 4; }
constexpr unsigned main_ifd = 8, exif_ifd = main_ifd + directory(5);
constexpr unsigned ratios = exif_ifd + directory(12);
constexpr unsigned thumb_ifd = ratios + 4*8, thumb_data = thumb_ifd + directory(7);
constexpr unsigned header_size = signature + thumb_ifd, image_start = signature + thumb_data;
static_assert(image_start < limit);

void put16(uint8_t *p, uint32_t n)
{
    p[0] = uint8_t(n);
    p[1] = uint8_t(n >> 8);
}
void put32(uint8_t *p, uint32_t n)
{
    put16(p, n);
    put16(p+2, n >> 16);
}
void rational(uint8_t *p, uint32_t n, uint32_t d)
{
    put32(p, n);
    put32(p+4, d);
}
enum Type { short_value = 3, long_value = 4, fraction = 5, bytes = 7 };
struct Tag { uint16_t id; Type type; uint32_t value; };

template<size_t N>
void writeDirectory(uint8_t *p, const Tag (&tags)[N], unsigned next = 0)
{
    put16(p, N);
    p += 2;
    for (const auto &tag : tags) {
        put16(p, tag.id);
        put16(p+2, tag.type);
        put32(p+4, tag.type == bytes ? 4 : 1);
        put32(p+8, tag.value);
        p += 12;
    }
    put32(p, next);
}

// No location, timestamps, serial numbers or user fields. The shutter
// parameters are those reported to Camera3 for this particular frame.
void header(uint8_t *app, unsigned w, unsigned h, unsigned orientation,
            Shot shot, unsigned thumbnail_length)
{
    memcpy(app, "Exif\0\0II", 8);
    auto *t = app + signature;
    put16(t+2, 42);
    put32(t+4, main_ifd);
    writeDirectory<5>(t+main_ifd, {
        {0x0112, short_value, orientation},
        {0x011a, fraction, ratios}, {0x011b, fraction, ratios},
        {0x0128, short_value, 2}, {0x8769, long_value, exif_ifd}
    }, thumbnail_length ? thumb_ifd : 0);
    writeDirectory<12>(t+exif_ifd, {
        {0x829a, fraction, ratios+8}, {0x829d, fraction, ratios+16},
        {0x8827, short_value, unsigned(shot.iso)},
        {0x9000, bytes, 0x32333230}, // Exif 0232
        {0x9101, bytes, 0x00030201}, // Y, Cb, Cr
        {0x9209, short_value, 0x20}, // no flash hardware
        {0x920a, fraction, ratios+24},
        {0xa000, bytes, 0x30303130}, // Flashpix 0100
        {0xa001, short_value, 1},    // sRGB
        {0xa002, long_value, w}, {0xa003, long_value, h},
        {0xa403, short_value, 0}     // automatic white balance
    });
    rational(t+ratios, 72, 1);
    rational(t+ratios+8, uint32_t(shot.exposure_ns), 1000000000);
    rational(t+ratios+16, aperture10[shot.sensor], 10);
    rational(t+ratios+24, focal100[shot.sensor], 100);
    if (thumbnail_length) {
        writeDirectory<7>(t+thumb_ifd, {
            {0x0103, short_value, 6}, {0x0112, short_value, orientation},
            {0x011a, fraction, ratios}, {0x011b, fraction, ratios},
            {0x0128, short_value, 2}, {0x0201, long_value, thumb_data},
            {0x0202, long_value, thumbnail_length}
        });
    }
}

// Crop the final primary image, not the original sensor buffer. Integrate
// each output footprint so fine text and lines do not just alias away.
void reduce(const Color *input, unsigned w, unsigned h, Color *output, unsigned tw, unsigned th)
{
    const unsigned cw = w*th > h*tw ? h*tw/th : w;
    const unsigned ch = w*th > h*tw ? h : w*th/tw;
    const unsigned left = (w-cw)/2, top = (h-ch)/2;
    for (unsigned y = 0; y < th; ++y) {
        unsigned y0 = top + (y*ch + th/2)/th, y1 = top + ((y+1)*ch + th/2)/th;
        for (unsigned x = 0; x < tw; ++x) {
            unsigned x0 = left + (x*cw + tw/2)/tw, x1 = left + ((x+1)*cw + tw/2)/tw;
            unsigned n = (x1-x0)*(y1-y0), r = n/2, g = n/2, b = n/2;
            for (unsigned row = y0; row < y1; ++row) {
                auto *p = input + row*w + x0;
                for (unsigned col = x0; col < x1; ++col, ++p) {
                    r += p->r;
                    g += p->g;
                    b += p->b;
                }
            }
            *output++ = {uint8_t(r/n), uint8_t(g/n), uint8_t(b/n)};
        }
    }
}
} // namespace

size_t jpeg(const Color *pixels, unsigned w, unsigned h, int quality, int degrees,
            uint8_t *out, size_t capacity, Shot shot, Thumbnail thumb)
{
    if (!pixels || !out || !w || !h || w > max_width || h > max_height || !capacity ||
        quality < 1 || quality > 100 || degrees < 0 || degrees >= 360 || degrees % 90 ||
        shot.sensor > 1 || shot.iso < 1 || shot.iso > UINT16_MAX ||
        shot.exposure_ns < 1 || shot.exposure_ns > UINT32_MAX || !thumb.supported()) return 0;
    constexpr unsigned orientations[] = {1, 6, 3, 8};
    const unsigned orientation = orientations[degrees/90];
    if (!thumb.w) {
        uint8_t app[header_size];
        header(app, w, h, orientation, shot, 0);
        return compress(pixels, w, h, quality, out, capacity, app, sizeof(app));
    }
    const unsigned tw = thumb.w, th = thumb.h;
    if (tw > w || th > h || !thumb.quality || thumb.quality > 100) return 0;
    size_t workspace = limit + tw*th*sizeof(Color);
    auto *app = static_cast<uint8_t *>(malloc(workspace));
    if (!app) return 0;
    static_assert(alignof(Color) == 1);
    auto *small = reinterpret_cast<Color *>(app+limit);
    reduce(pixels, w, h, small, tw, th);
    size_t length = compress(small, tw, th, thumb.quality, app+image_start,
                             limit-image_start, nullptr, 0);
    size_t size = 0;
    if (length) {
        header(app, w, h, orientation, shot, length);
        size = compress(pixels, w, h, quality, out, capacity, app, image_start+length);
    }
    explicit_bzero(app, workspace);
    free(app);
    return size;
}
} // namespace t733
