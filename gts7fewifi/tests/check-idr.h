// SPDX-License-Identifier: GPL-2.0-only
// In-memory comparisons for sensor test patterns. Sample all three channels
// at both edges and within the picture, including the final chroma row.
#pragma once
#include <wels/codec_api.h>
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <vector>

class CheckIdr {
    static constexpr unsigned cols = 64, rows = 36;
    struct Grid {
        uint8_t values[3][rows][cols]{};
        void read(const android_ycbcr &planes, unsigned w, unsigned h)
        {
            auto *luma = static_cast<const uint8_t *>(planes.y);
            auto *cb = static_cast<const uint8_t *>(planes.cb);
            auto *cr = static_cast<const uint8_t *>(planes.cr);
            CHECK(luma && cb && cr && planes.ystride >= w &&
                  (planes.chroma_step == 1 || planes.chroma_step == 2) &&
                  planes.cstride >= w / 2 * planes.chroma_step);
            for (unsigned y = 0; y < rows; ++y) {
                unsigned r = (h - 1) * y / (rows - 1);
                for (unsigned x = 0; x < cols; ++x) {
                    unsigned c = (w - 1) * x / (cols - 1);
                    size_t idx = r / 2 * planes.cstride + c / 2 * planes.chroma_step;
                    values[0][y][x] = luma[r * planes.ystride + c];
                    values[1][y][x] = cb[idx];
                    values[2][y][x] = cr[idx];
                }
            }
        }
    };
    std::vector<Grid> original;
    std::vector<std::vector<uint8_t>> encoded;
public:
    void sample(const android_ycbcr &planes, unsigned w, unsigned h)
    {
        original.emplace_back().read(planes, w, h);
    }
    void packet(const uint8_t *data, unsigned length)
    {
        CHECK(length && length <= 4U << 20 && encoded.size() < original.size());
        encoded.emplace_back(data, data + length);
    }
    void verify(unsigned width, unsigned height, unsigned expected)
    {
        CHECK(expected && original.size() == expected && encoded.size() == expected);
        ISVCDecoder *dec = nullptr;
        CHECK(!WelsCreateDecoder(&dec) && dec);
        SDecodingParam cfg{};
        cfg.sVideoProperty.eVideoBsType = VIDEO_BITSTREAM_AVC;
        cfg.eEcActiveIdc = ERROR_CON_DISABLE;
        double worst[3]{};
        unsigned flushed = 0;
        for (unsigned n = 0; n < expected; ++n) {
            // Each access unit must be decodable on its own. High profile
            // decoders can keep a picture in their reorder buffer at EOS.
            CHECK(!dec->Initialize(&cfg));
            auto &idr = encoded[n];
            uint8_t *img[3]{};
            SBufferInfo info{};
            CHECK(dec->DecodeFrameNoDelay(idr.data(), idr.size(), img, &info) == dsErrorFree);
            if (!info.iBufferStatus) {
                int eos = 1, delayed = 0;
                CHECK(!dec->SetOption(DECODER_OPTION_END_OF_STREAM, &eos));
                CHECK(!dec->GetOption(DECODER_OPTION_NUM_OF_FRAMES_REMAINING_IN_BUFFER, &delayed));
                if (delayed != 1) printf("IDR %u unexpected reorder count %d\n", n, delayed);
                CHECK(delayed == 1);
                info = {};
                CHECK(dec->FlushFrame(img, &info) == dsErrorFree);
                ++flushed;
            }
            auto &pic = info.UsrData.sSystemBuffer;
            if (!n || !info.iBufferStatus || pic.iWidth != int(width) || pic.iHeight != int(height))
                printf("IDR %u status=%d visible=%dx%d flushed=%u\n", n,
                       info.iBufferStatus, pic.iWidth, pic.iHeight, flushed);
            CHECK(info.iBufferStatus && pic.iWidth == int(width) && pic.iHeight == int(height));
            CHECK(pic.iStride[0] >= int(width) && pic.iStride[1] >= int(width / 2));
            android_ycbcr planes{};
            planes.y = info.pDst[0];
            planes.cb = info.pDst[1];
            planes.cr = info.pDst[2];
            planes.ystride = pic.iStride[0];
            planes.cstride = pic.iStride[1];
            planes.chroma_step = 1;
            Grid decoded;
            decoded.read(planes, width, height);
            for (unsigned p = 0; p < 3; ++p) {
                unsigned delta = 0;
                int lo = 255, hi = 0;
                for (unsigned y = 0; y < rows; ++y) {
                    for (unsigned x = 0; x < cols; ++x) {
                        int value = original[n].values[p][y][x];
                        lo = std::min(lo, value);
                        hi = std::max(hi, value);
                        delta += std::abs(value - decoded.values[p][y][x]);
                    }
                }
                CHECK(hi - lo > (p ? 30 : 80));
                worst[p] = std::max(worst[p], double(delta) / (cols * rows));
            }
            CHECK(!dec->Uninitialize());
        }
        WelsDestroyDecoder(dec);
        printf("IDR readback %ux%u count=%u max_mean_error=%.2f,%.2f,%.2f\n",
               width, height, expected, worst[0], worst[1], worst[2]);
        for (double error : worst) CHECK(error < 8.0);
        puts("PASS IDR dimensions and sampled Y, Cb and Cr");
    }
};
