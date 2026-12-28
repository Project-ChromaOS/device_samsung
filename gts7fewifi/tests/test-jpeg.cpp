/* SPDX-License-Identifier: GPL-2.0-only */
// Exercise the production encoder with synthetic crops. libexif is used
// only here as an independent reader, not linked into the camera library.
#include "encode.h"
#include "check-jpeg.h"
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <jpeglib.h>
#include <libexif/exif-data.h>
#include <libexif/exif-utils.h>
#include <random>
#include <vector>

using namespace t733;
namespace {
constexpr unsigned w = 640;
constexpr unsigned rows[] = {360, 480};
constexpr Thumbnail previews[] = {{}, {160,90}, {160,120}};
constexpr unsigned orientations[] = {1,6,3,8};
constexpr Shot cameras[] = {{0, 10435875, 120}, {1, 33334000, 2000}};
constexpr Color green{35,180,53};
constexpr Color red{225,20,40};
constexpr Color blue{10,30,236};

ExifEntry *entry(ExifData *ex, ExifIfd ifd, ExifTag key, ExifFormat fmt)
{
    auto *e = exif_content_get_entry(ex->ifd[ifd], key);
    assert(e && e->format == fmt && e->components == 1);
    return e;
}

void inspect(const std::vector<uint8_t> &out, unsigned n, unsigned h, Shot shot,
             int angle, Thumbnail thumb)
{
    unsigned bytes = 0;
    auto matches = [&](unsigned size, unsigned rotation, int iso, Thumbnail expected) {
        return checkjpeg::verify(&out[1],size,w,h,rotation,shot.sensor,
                                 shot.exposure_ns,iso,expected,&bytes);
    };
    unsigned orientation = orientations[angle/90];
    assert(!matches(36,orientation,shot.iso,thumb));
    assert(!matches(n,orientations[(angle/90+1)%4],shot.iso,thumb));
    assert(!matches(n,orientation,shot.iso+1,thumb));
    assert(!matches(n,orientation,shot.iso,thumb.w ? Thumbnail{} : Thumbnail{160,90}));
    if (thumb.w) {
        assert(!matches(n,orientation,shot.iso,{160,210-thumb.h,thumb.quality}));
        assert(!matches(n,orientation,shot.iso,{160,thumb.h,10}));
    }
    assert(matches(n,orientation,shot.iso,thumb));
    auto *ex = exif_data_new_from_data(&out[1], n);
    assert(ex && exif_data_get_byte_order(ex) == EXIF_BYTE_ORDER_INTEL);
    assert(ex->size == bytes);
    constexpr auto order = EXIF_BYTE_ORDER_INTEL;
    auto small = [&](ExifIfd id, ExifTag tag) {
        return exif_get_short(entry(ex,id,tag,EXIF_FORMAT_SHORT)->data,order);
    };
    auto number = [&](ExifTag tag) {
        return exif_get_long(entry(ex,EXIF_IFD_EXIF,tag,EXIF_FORMAT_LONG)->data,order);
    };
    auto ratio = [&](ExifTag tag, unsigned num, unsigned den) {
        auto r = exif_get_rational(entry(ex,EXIF_IFD_EXIF,tag,EXIF_FORMAT_RATIONAL)->data,order);
        assert(r.numerator == num && r.denominator == den);
    };
    assert(ex->ifd[EXIF_IFD_GPS]->count == 0);
    assert(small(EXIF_IFD_0,EXIF_TAG_ORIENTATION) == orientations[angle/90]);
    assert(small(EXIF_IFD_EXIF,EXIF_TAG_ISO_SPEED_RATINGS) == shot.iso);
    assert(small(EXIF_IFD_EXIF,EXIF_TAG_FLASH) == 32);
    assert(small(EXIF_IFD_EXIF,EXIF_TAG_WHITE_BALANCE) == 0);
    ratio(EXIF_TAG_EXPOSURE_TIME,shot.exposure_ns,1000000000);
    ratio(EXIF_TAG_FNUMBER,shot.sensor ? 22 : 19,10);
    ratio(EXIF_TAG_FOCAL_LENGTH,shot.sensor ? 212 : 291,100);
    assert(number(EXIF_TAG_PIXEL_X_DIMENSION) == w);
    assert(number(EXIF_TAG_PIXEL_Y_DIMENSION) == h);
    if (!thumb.w) {
        assert(!ex->data && !ex->size);
        exif_data_unref(ex);
        return;
    }
    assert(ex->data && ex->size > 200 && ex->size < 65533);
    assert(small(EXIF_IFD_1,EXIF_TAG_COMPRESSION) == 6);
    assert(small(EXIF_IFD_1,EXIF_TAG_ORIENTATION) == orientations[angle/90]);
    jpeg_decompress_struct dec{};
    jpeg_error_mgr error{};
    dec.err = jpeg_std_error(&error);
    jpeg_create_decompress(&dec);
    jpeg_mem_src(&dec, ex->data, ex->size);
    assert(jpeg_read_header(&dec,TRUE) == JPEG_HEADER_OK);
    assert(int(dec.image_width) == thumb.w && int(dec.image_height) == thumb.h);
    assert(!dec.saw_JFIF_marker && !dec.marker_list);
    // Check the luma quantization table to detect ignored thumbnail quality.
    int scale = jpeg_quality_scaling(thumb.quality);
    assert(dec.quant_tbl_ptrs[0]->quantval[0] == std::clamp((16*scale + 50)/100, 1, 255));
    jpeg_start_decompress(&dec);
    assert(dec.output_components == 3);
    while (dec.output_scanline < dec.output_height) {
        int y = dec.output_scanline;
        Color row[160];
        JSAMPROW ptr = reinterpret_cast<JSAMPROW>(row);
        assert(jpeg_read_scanlines(&dec,&ptr,1) == 1);
        // A mismatched ratio crops out the coloured border of the primary.
        // Matching ratios preserve the two unequal ends without flipping.
        for (int x : {3, 80, 156}) {
            if (y != 3 && y != thumb.h/2 && y != thumb.h-4) continue;
            Color expected = green;
            if (h == 480 && thumb.h == 120) expected = y < 10 ? red : y > 110 ? blue : green;
            if (h == 360 && thumb.h == 90) expected = x < 10 ? red : x > 150 ? blue : green;
            int tolerance = thumb.quality < 55 ? 12 : 6;
            assert(std::abs(row[x].r - expected.r) < tolerance);
            assert(std::abs(row[x].g - expected.g) < tolerance);
            assert(std::abs(row[x].b - expected.b) < tolerance);
        }
    }
    assert(jpeg_finish_decompress(&dec) && !error.num_warnings);
    jpeg_destroy_decompress(&dec);
    exif_data_unref(ex);
}

void basic()
{
    std::vector<uint8_t> out(1024*1024);
    std::vector<Color> image(w*480);
    unsigned count = 0;
    for (auto h : rows) {
        for (unsigned y = 0; y < h; ++y)
            for (unsigned x = 0; x < w; ++x)
                image[y*w+x] = h == 480 ? (y < 56 ? red : y >= h-56 ? blue : green) :
                                         (x < 72 ? red : x >= w-72 ? blue : green);
        for (Shot s : cameras)
            for (int degree = 0; degree < 360; degree += 90)
                for (auto thumb : previews)
                    for (uint8_t quality : {45,75,90,100}) {
                        thumb.quality = quality;
                        std::fill(out.begin(),out.end(),0x77);
                        size_t n = jpeg(image.data(), w, h, 88, degree, &out[1], out.size()-2, s, thumb);
                        assert(n > 0 && n < out.size()-2);
                        assert(out[0] == 0x77 && out[n+1] == 0x77 && out.back() == 0x77);
                        inspect(out,n,h,s,degree,thumb);
                        ++count;
                    }
    }
    std::printf("PASS %u JPEG cases, EXIF dimensions, lens, exposure, ISO, orientation, crop and thumbnail quality\n",count);
}

void bounds()
{
    constexpr unsigned h = 480;
    std::vector<uint8_t> out(1024*1024,0x33);
    std::vector<Color> image(w*h);
    std::mt19937 rng(733);
    auto encode = [&](Shot shot, Thumbnail thumb, size_t cap) {
        return jpeg(image.data(),w,h,100,0,&out[1],cap,shot,thumb);
    };
    constexpr Shot shot = cameras[0];
    constexpr Thumbnail thumb{160,120,100};
    for (Thumbnail invalid : {Thumbnail{-1,-1}, {0,120}, {160,0}, {1,1},
                              {160,90,0}, {160,120,101}, {INT32_MAX,INT32_MAX}})
        assert(!encode(shot,invalid,out.size()-2));
    for (Shot bad : {Shot{2,1,100}, {0,0,100}, {1,100,0}, {0,1,65536}, {0,INT64_MAX,200}})
        assert(!encode(bad,thumb,out.size()-2));
    assert(!jpeg(image.data(),159,h,80,0,&out[1],100,shot,thumb));
    assert(!jpeg(image.data(),w,89,80,0,&out[1],100,shot,thumb));
    for (auto &p : image) p = {uint8_t(rng()),uint8_t(rng()),uint8_t(rng())};
    for (unsigned capacity : {0,1,2,17,239,65533,65535,65536,262144}) {
        std::fill(out.begin(),out.end(),0x33);
        assert(!encode(shot,thumb,capacity));
        assert(out[0] == 0x33 && out[capacity+1] == 0x33);
    }
    unsigned largest = 0;
    for (int pass = 0; pass < 24; ++pass) {
        // Maximize detail in the thumbnail by aligning noise to its footprint.
        for (unsigned y = 0; y < h; y += 4)
            for (unsigned x = 0; x < w; x += 4) {
                auto sample = [&] { return uint8_t(pass & 1 ? rng() & 255 : (rng()&1)*255); };
                Color pixel{sample(), sample(), sample()};
                for (unsigned j = 0; j < 4; ++j)
                    std::fill_n(&image[(y+j)*w+x],4,pixel);
            }
        auto n = encode(shot,thumb,out.size()-2);
        assert(n > 0 && out.front() == 0x33 && out.back() == 0x33);
        auto *ex = exif_data_new_from_data(&out[1],n);
        assert(ex && ex->size > 12000 && ex->size < 65533);
        largest = std::max(largest,ex->size);
        exif_data_unref(ex);
    }
    std::printf("PASS invalid JPEG settings and short writes, 24 synthetic high-detail thumbnails, largest %u bytes\n",largest);
}
} // namespace

int main()
{
    basic();
    bounds();
}
