// SPDX-License-Identifier: GPL-2.0-only
#include "metadata.h"
#include "encode.h"
#include <cros-camera/camera_buffer_manager.h>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <poll.h>
#include <unistd.h>

namespace t733 {
using Manager = cros::CameraBufferManager;
namespace {
constexpr uint32_t fourcc(char a, char b, char c, char d)
{
    return uint32_t(a) | (uint32_t(b) << 8) | (uint32_t(c) << 16) | (uint32_t(d) << 24);
}

bool writeMapped(Isp &isp, Manager *mgr, const camera3_stream_buffer_t &out,
                 Settings settings, Shot shot, int *encoded)
{
    buffer_handle_t handle = *out.buffer;
    unsigned w = out.stream->width, h = out.stream->height;
    size_t size = Manager::GetPlaneSize(handle, 0);
    unsigned planes = Manager::GetNumPlanes(handle);
    if (!size || !planes) return false;
    if (out.stream->format == jpeg_format) {
        void *addr = nullptr;
        // Chromium reads the footer at the end of the logical R8 row.
        // The allocator can pad the plane beyond that point.
        size_t row = Manager::GetWidth(handle);
        if (planes != 1 || Manager::GetHeight(handle) != 1 ||
            row <= sizeof(camera3_jpeg_blob_t) || row > size ||
            Manager::GetHalPixelFormat(handle) != jpeg_format ||
            mgr->Lock(handle, 0, 0, 0, 0, 0, &addr)) return false;
        bool ok = false;
        if (addr) {
            auto *data = static_cast<uint8_t *>(addr);
            size_t capacity = row - sizeof(camera3_jpeg_blob_t);
            size_t bytes = jpeg(isp.scale(w,h), w, h, settings.quality, settings.orientation,
                                data, capacity, shot, settings.thumb);
            if (bytes) {
                camera3_jpeg_blob_t footer{};
                footer.jpeg_blob_id = CAMERA3_JPEG_BLOB_ID;
                footer.jpeg_size = bytes;
                memcpy(data + capacity, &footer, sizeof(footer));
                *encoded = bytes;
                ok = true;
            }
        }
        return !mgr->Unlock(handle) && ok;
    }

    if (w != Manager::GetWidth(handle) || h != Manager::GetHeight(handle)) return false;
    if (planes == 1 && out.stream->format == opaque_format) {
        uint32_t fmt = Manager::GetDrmPixelFormat(handle);
        bool bgr = fmt == fourcc('X','R','2','4') || fmt == fourcc('A','R','2','4');
        if (!bgr && fmt != fourcc('X','B','2','4') && fmt != fourcc('A','B','2','4'))
            return false;
        void *addr = nullptr;
        size_t stride = Manager::GetPlaneStride(handle, 0);
        if (stride > size / h || mgr->Lock(handle, 0, 0, 0, w, h, &addr)) return false;
        bool ok = isp.rgb(static_cast<uint8_t *>(addr), stride, w, h, bgr);
        return !mgr->Unlock(handle) && ok;
    }

    if (planes != 2 && planes != 3) return false;
    android_ycbcr layout{};
    if (mgr->LockYCbCr(handle, 0, 0, 0, w, h, &layout)) return false;
    Yuv dst{static_cast<uint8_t *>(layout.y), static_cast<uint8_t *>(layout.cb),
            static_cast<uint8_t *>(layout.cr), layout.ystride, layout.cstride,
            layout.chroma_step};
    bool ok = dst.y_stride <= size / h &&
              dst.c_stride <= Manager::GetPlaneSize(handle, 1) / (h/2) &&
              (planes == 2 ? dst.c_step == 2 :
               dst.c_step == 1 && dst.c_stride <= Manager::GetPlaneSize(handle, 2) / (h/2)) &&
              isp.yuv(dst, w, h);
    return !mgr->Unlock(handle) && ok;
}
} // namespace

bool fill(Isp &isp, camera3_stream_buffer_t &out, Settings settings, Shot shot, int *encoded)
{
    out.release_fence = -1;
    if (out.acquire_fence >= 0) {
        pollfd fd{out.acquire_fence, POLLIN, 0};
        int ret;
        do ret = poll(&fd, 1, 175); while (ret < 0 && errno == EINTR);
        out.acquire_fence = -1;
        if (ret != 1 || !(fd.revents & POLLIN)) {
            out.release_fence = fd.fd;
            return false;
        }
        close(fd.fd);
    }
    auto *mgr = Manager::GetInstance();
    auto handle = *out.buffer;
    if (!mgr || !Manager::IsValidBuffer(handle) || mgr->Register(handle)) return false;
    bool ok = writeMapped(isp, mgr, out, settings, shot, encoded);
    if (!ok)
        fprintf(stderr, "T733 mapping failed for format %d, DRM %08x, %u planes\n",
                out.stream->format, Manager::GetDrmPixelFormat(handle),
                Manager::GetNumPlanes(handle));
    return !mgr->Deregister(handle) && ok;
}
} // namespace t733
