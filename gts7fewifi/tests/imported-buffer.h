// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <cros-camera/camera_buffer_manager.h>
#include <cstdlib>
#include <cstring>
#include <unistd.h>

// Register() on a buffer allocated in this process only increments its
// reference count. A separate native handle and duplicated plane fds make
// the HAL import the DMA-BUF, as happens when Chromium supplies a buffer.
struct ImportedBuffer {
    buffer_handle_t handle = nullptr;

    ImportedBuffer() = default;
    ImportedBuffer(const ImportedBuffer &) = delete;
    ImportedBuffer &operator=(const ImportedBuffer &) = delete;
    ~ImportedBuffer()
    {
        if (!handle) return;
        for (int i = 0; i < handle->numFds; ++i)
            if (handle->data[i] >= 0) close(handle->data[i]);
        free(const_cast<native_handle_t *>(handle));
    }

    bool copy(buffer_handle_t src)
    {
        if (handle || !src || src->version != int(sizeof(native_handle_t)) ||
            src->numFds < 1 || src->numFds > 4 || src->numInts < 1 ||
            src->numInts > NATIVE_HANDLE_MAX_INTS) return false;
        size_t bytes = sizeof(native_handle_t) + (src->numFds + src->numInts) * sizeof(int);
        auto *dst = static_cast<native_handle_t *>(malloc(bytes));
        if (!dst) return false;
        memcpy(dst, src, bytes);
        handle = dst;
        for (int i = 0; i < src->numFds; ++i) dst->data[i] = -1;
        for (int i = 0; i < src->numFds; ++i) {
            if (src->data[i] < 0) continue;
            dst->data[i] = dup(src->data[i]);
            if (dst->data[i] < 0) return false;
        }
        if (!cros::CameraBufferManager::IsValidBuffer(handle)) return false;
        unsigned planes = cros::CameraBufferManager::GetNumPlanes(src);
        if (!planes || planes > unsigned(src->numFds)) return false;
        for (unsigned i = 0; i < planes; ++i) {
            int fd = cros::CameraBufferManager::GetPlaneFd(handle, i);
            if (fd < 0 || fd == cros::CameraBufferManager::GetPlaneFd(src, i)) return false;
        }
        return true;
    }
};
