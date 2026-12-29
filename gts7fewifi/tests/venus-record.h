// SPDX-License-Identifier: GPL-2.0-only
// Diagnostic H.264 client. Only feed sensor test patterns in memory.
#pragma once
#include <cros-camera/camera_buffer_manager.h>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <unistd.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include "check-idr.h"

class VenusRecord {
    static constexpr auto raw = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    static constexpr auto coded = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    static constexpr unsigned maxBuffers = 32;
    static constexpr unsigned pool = 8;
    struct Buffer {
        uint8_t *data = nullptr;
        unsigned length = 0;
        int dmabuf = -1; // Borrowed until STREAMOFF, owned by CameraBufferManager.
    };
    struct Queue {
        v4l2_buf_type type;
        v4l2_memory memory = V4L2_MEMORY_MMAP;
        unsigned count = 0;
        Buffer buffers[maxBuffers]{};
    } input{raw}, output{coded};
    int fd = -1;
    unsigned width, height, stride, lines, imageBytes;
    unsigned submitted = 0, received = 0;
    uint64_t timestamps[pool]{};
    CheckIdr checks;
    const bool cameraApp;
    // Chromium 150 MediaRecorder requests the next keyframe when the
    // counter strictly exceeds 100 frames since the previous request.
    unsigned interval() const { return cameraApp ? 101 : 30; }

    void call(unsigned long cmd, void *arg, unsigned line)
    {
        int rc;
        do rc = ioctl(fd, cmd, arg); while (rc < 0 && errno == EINTR);
        if (rc < 0) {
            fprintf(stderr, "Venus ioctl %#lx line %u errno %d\n", cmd, line, errno);
            _exit(1);
        }
    }
#define VIO(cmd, arg) call(VIDIOC_##cmd, &(arg), __LINE__)
    void set(unsigned id, int value)
    {
        v4l2_ext_control c{};
        c.id = id;
        c.value = value;
        v4l2_ext_controls controls{};
        controls.ctrl_class = V4L2_CTRL_CLASS_MPEG;
        controls.count = 1;
        controls.controls = &c;
        VIO(S_EXT_CTRLS, controls);
    }
    void verifyMenu(unsigned id, unsigned value)
    {
        v4l2_queryctrl ctrl{};
        ctrl.id = id;
        VIO(QUERYCTRL, ctrl);
        CHECK(ctrl.type == V4L2_CTRL_TYPE_MENU && int(value) >= ctrl.minimum &&
              int(value) <= ctrl.maximum && !(ctrl.flags & V4L2_CTRL_FLAG_DISABLED));
        v4l2_querymenu menu{};
        menu.id = id;
        menu.index = value;
        VIO(QUERYMENU, menu);
    }
    void appControls()
    {
        // Match the upstream ARM MediaRecorder path with hardware VBR off.
        // Do not change the supported formats or enable features in Chrome.
        verifyMenu(V4L2_CID_MPEG_VIDEO_H264_PROFILE, V4L2_MPEG_VIDEO_H264_PROFILE_HIGH);
        verifyMenu(V4L2_CID_MPEG_VIDEO_BITRATE_MODE, V4L2_MPEG_VIDEO_BITRATE_MODE_CBR);
        set(V4L2_CID_MPEG_VIDEO_H264_LOOP_FILTER_MODE,
            V4L2_MPEG_VIDEO_H264_LOOP_FILTER_MODE_ENABLED);
        set(V4L2_CID_MPEG_VIDEO_H264_8X8_TRANSFORM, 1);
        set(V4L2_CID_MPEG_VIDEO_H264_MAX_QP, 51);
        set(V4L2_CID_MPEG_VIDEO_H264_MIN_QP, 18);
        // V4L2Device falls back to the maximum if zero is unsupported.
        v4l2_ext_control gop{};
        gop.id = V4L2_CID_MPEG_VIDEO_GOP_SIZE;
        v4l2_ext_controls cs{};
        cs.ctrl_class = V4L2_CTRL_CLASS_MPEG;
        cs.count = 1;
        cs.controls = &gop;
        if (ioctl(fd, VIDIOC_S_EXT_CTRLS, &cs) < 0) {
            CHECK(errno == EINVAL || errno == ERANGE);
            v4l2_query_ext_ctrl query{};
            query.id = gop.id;
            VIO(QUERY_EXT_CTRL, query);
            CHECK(query.maximum >= 600 && query.maximum <= 65535);
            gop.value = int(query.maximum);
            VIO(S_EXT_CTRLS, cs);
        }
        unsigned bitrate = width * height * 2;
        set(V4L2_CID_MPEG_VIDEO_BITRATE_MODE, V4L2_MPEG_VIDEO_BITRATE_MODE_CBR);
        set(V4L2_CID_MPEG_VIDEO_BITRATE, bitrate);
        printf("Recorder controls High CBR bps=%u gop=%d interval=%u\n",
               bitrate, gop.value, interval());
    }
    static v4l2_buffer request(const Queue &q, v4l2_plane &plane)
    {
        v4l2_buffer b{};
        b.type = q.type;
        b.memory = q.memory;
        b.length = 1;
        b.m.planes = &plane;
        return b;
    }
    void allocate(Queue &q)
    {
        v4l2_requestbuffers r{};
        r.count = q.memory == V4L2_MEMORY_DMABUF ? maxBuffers : pool;
        r.type = q.type;
        r.memory = q.memory;
        VIO(REQBUFS, r);
        CHECK(r.count >= pool && r.count <= maxBuffers);
        q.count = r.count;
        if (q.memory == V4L2_MEMORY_DMABUF) return;
        for (unsigned i = 0; i < q.count; ++i) {
            v4l2_plane plane{};
            auto b = request(q, plane);
            b.index = i;
            VIO(QUERYBUF, b);
            CHECK(b.length == 1 && plane.length && plane.length <= 16U << 20);
            void *addr = mmap(nullptr, plane.length, PROT_READ | PROT_WRITE, MAP_SHARED,
                              fd, plane.m.mem_offset);
            CHECK(addr != MAP_FAILED);
            q.buffers[i] = {static_cast<uint8_t *>(addr), plane.length};
            if (q.type == raw) {
                CHECK(plane.length >= imageBytes && imageBytes >= stride * lines * 3 / 2);
                memset(addr, 16, stride * lines);
                memset(q.buffers[i].data + stride * lines, 128, imageBytes - stride * lines);
            }
        }
    }
    void enqueue(const Queue &q, unsigned index, uint64_t ts = 0)
    {
        CHECK(index < q.count);
        v4l2_plane plane{};
        auto b = request(q, plane);
        b.index = index;
        b.field = V4L2_FIELD_NONE;
        plane.length = q.buffers[index].length;
        if (q.memory == V4L2_MEMORY_DMABUF) {
            plane.m.fd = q.buffers[index].dmabuf;
            CHECK(plane.m.fd >= 0 && plane.length == imageBytes);
        }
        if (q.type == raw) {
            b.timestamp.tv_sec = ts / 1000000;
            b.timestamp.tv_usec = ts % 1000000;
            plane.bytesused = stride * lines * 3 / 2;
        }
        VIO(QBUF, b);
    }
    v4l2_buffer dequeue(const Queue &q, v4l2_plane &plane)
    {
        pollfd p{fd, short(q.type == raw ? POLLOUT : POLLIN), 0};
        int rc;
        do rc = poll(&p, 1, 2400); while (rc < 0 && errno == EINTR);
        CHECK(rc == 1 && (p.revents & p.events));
        auto b = request(q, plane);
        VIO(DQBUF, b);
        CHECK(b.index < q.count && b.length == 1 && !(b.flags & V4L2_BUF_FLAG_ERROR));
        return b;
    }
    void stop(Queue &q)
    {
        VIO(STREAMOFF, q.type);
        if (q.memory == V4L2_MEMORY_DMABUF) return;
        for (unsigned i = 0; i < q.count; ++i)
            CHECK(!munmap(q.buffers[i].data, q.buffers[i].length));
    }
    void collect()
    {
        CHECK(received < submitted);
        v4l2_plane plane{};
        auto b = dequeue(output, plane);
        CHECK(b.sequence == received && !(b.flags & V4L2_BUF_FLAG_LAST));
        CHECK(plane.bytesused > plane.data_offset && plane.bytesused <= output.buffers[b.index].length);
        uint64_t ts = uint64_t(b.timestamp.tv_sec) * 1000000 + b.timestamp.tv_usec;
        CHECK(ts == timestamps[received % pool]);
        auto *data = output.buffers[b.index].data + plane.data_offset;
        unsigned length = plane.bytesused - plane.data_offset;
        bool idr = false, sps = false, pps = false, slice = false;
        for (unsigned i = 3; i < length; ++i) {
            if (data[i-3] || data[i-2] || data[i-1] != 1) continue;
            switch (data[i] & 31) {
            case 1: slice = true; break;
            case 5: idr = true; break;
            case 7: sps = true; break;
            case 8: pps = true; break;
            }
        }
        CHECK(idr || slice);
        CHECK(idr == bool(b.flags & V4L2_BUF_FLAG_KEYFRAME));
        if (idr != (received % interval() == 0))
            printf("unexpected IDR status frame=%u idr=%u\n", received, unsigned(idr));
        CHECK(idr == (received % interval() == 0));
        if (idr) {
            CHECK(sps && pps);
            checks.packet(data, length);
            ++keys;
        }
        bytes += length;
        enqueue(output, b.index);
        v4l2_plane src{};
        auto consumed = dequeue(input, src);
        CHECK(consumed.index == received % pool);
        ++received;
    }
public:
    uint64_t bytes = 0;
    unsigned keys = 0;
    VenusRecord(unsigned w, unsigned h, bool direct, bool app)
        : width(w), height(h), cameraApp(app)
    {
        CHECK((w == 1280 && h == 720) || (w == 1920 && h == 1080));
        if (direct) input.memory = V4L2_MEMORY_DMABUF;
        fd = open("/dev/video-enc0", O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) fprintf(stderr, "open video-enc0 errno %d\n", errno);
        CHECK(fd >= 0);
        v4l2_capability cap{};
        VIO(QUERYCAP, cap);
        CHECK(!strcmp(reinterpret_cast<char *>(cap.driver), "qcom-venus") &&
              !strcmp(reinterpret_cast<char *>(cap.card), "Qualcomm Venus video encoder"));
        v4l2_format fmt{};
        fmt.type = coded;
        auto &p = fmt.fmt.pix_mp;
        p.width = width;
        p.height = height;
        p.pixelformat = V4L2_PIX_FMT_H264;
        p.num_planes = 1;
        p.plane_fmt[0].sizeimage = 2U << 20;
        VIO(S_FMT, fmt);
        CHECK(p.pixelformat == V4L2_PIX_FMT_H264 && p.num_planes == 1);
        fmt = {};
        fmt.type = raw;
        p.width = width;
        p.height = height;
        p.pixelformat = V4L2_PIX_FMT_NV12;
        p.field = V4L2_FIELD_NONE;
        p.num_planes = 1;
        VIO(S_FMT, fmt);
        CHECK(p.pixelformat == V4L2_PIX_FMT_NV12 && p.num_planes == 1);
        stride = p.plane_fmt[0].bytesperline;
        lines = p.height;
        imageBytes = p.plane_fmt[0].sizeimage;
        CHECK(stride >= width && stride <= 4096 && lines >= height && lines <= 2160);
        CHECK(imageBytes >= stride * lines * 3 / 2 && imageBytes <= 16U << 20);
        printf("Venus input=%s stride=%u lines=%u bytes=%u\n",
               direct ? "DMABUF" : "MMAP", stride, lines, imageBytes);
        v4l2_selection sel{};
        sel.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
        sel.target = V4L2_SEL_TGT_CROP;
        sel.r = {0, 0, width, height};
        VIO(S_SELECTION, sel);
        CHECK(sel.r.width == width && sel.r.height == height && !sel.r.left && !sel.r.top);
        if (!cameraApp)
            set(V4L2_CID_MPEG_VIDEO_BITRATE_MODE, V4L2_MPEG_VIDEO_BITRATE_MODE_VBR);
        set(V4L2_CID_MPEG_VIDEO_FRAME_RC_ENABLE, 1);
        set(V4L2_CID_MPEG_VIDEO_B_FRAMES, 0);
        set(V4L2_CID_MPEG_VIDEO_H264_PROFILE, V4L2_MPEG_VIDEO_H264_PROFILE_HIGH);
        set(V4L2_CID_MPEG_VIDEO_H264_LEVEL, V4L2_MPEG_VIDEO_H264_LEVEL_4_0);
        set(V4L2_CID_MPEG_VIDEO_HEADER_MODE, V4L2_MPEG_VIDEO_HEADER_MODE_JOINED_WITH_1ST_FRAME);
        set(V4L2_CID_MPEG_VIDEO_H264_I_PERIOD, 0);
        set(V4L2_CID_MPEG_VIDEO_H264_ENTROPY_MODE, V4L2_MPEG_VIDEO_H264_ENTROPY_MODE_CABAC);
        if (cameraApp) {
            appControls();
        } else {
            set(V4L2_CID_MPEG_VIDEO_GOP_SIZE, 30);
            set(V4L2_CID_MPEG_VIDEO_BITRATE, width == 1280 ? 8000000 : 12000000);
        }
        v4l2_streamparm parm{};
        parm.type = raw;
        parm.parm.output.timeperframe = {1, 30};
        VIO(S_PARM, parm);
        allocate(input);
        allocate(output);
        for (unsigned i = 0; i < output.count; ++i) enqueue(output, i);
    }
    VenusRecord(const VenusRecord &) = delete;
    VenusRecord &operator=(const VenusRecord &) = delete;
    bool expectsKey(unsigned index) const { return index % interval() == 0; }
    unsigned released() const { return received; }
    void reference(const android_ycbcr &p)
    {
        checks.sample(p, width, height);
    }
    void bind(unsigned index, buffer_handle_t handle)
    {
        using M = cros::CameraBufferManager;
        CHECK(index < pool && input.memory == V4L2_MEMORY_DMABUF && !submitted);
        CHECK(M::IsValidBuffer(handle) && M::GetWidth(handle) == width &&
              M::GetHeight(handle) == height && M::GetNumPlanes(handle) == 2 &&
              M::GetDrmPixelFormat(handle) == V4L2_PIX_FMT_NV12 && !M::GetModifier(handle));
        // Venus consumes a single linear NV12 DMA-BUF with aligned Y rows.
        // The camera API reports sizes without padding. Check the actual
        // extent and verify both plane fds refer to the same allocation.
        struct stat st[2]{};
        for (unsigned j = 0; j < 2; ++j) {
            int dma = M::GetPlaneFd(handle, j);
            CHECK(dma >= 0 && !fstat(dma, &st[j]) && st[j].st_size >= imageBytes);
            CHECK(M::GetPlaneStride(handle, j) == stride);
            CHECK(M::GetPlaneOffset(handle, j) == (j ? stride * lines : 0));
            CHECK(M::GetPlaneSize(handle, j) == stride * height / (1 + j));
        }
        CHECK(st[0].st_dev == st[1].st_dev && st[0].st_ino == st[1].st_ino);
        input.buffers[index] = {nullptr, imageBytes, M::GetPlaneFd(handle, 0)};
    }
    void copy(const android_ycbcr &p)
    {
        CHECK(input.memory == V4L2_MEMORY_MMAP);
        CHECK(submitted - received < pool);
        const unsigned i = submitted % pool;
        auto *addr = input.buffers[i].data;
        auto *y = static_cast<uint8_t *>(p.y);
        auto *cb = static_cast<uint8_t *>(p.cb);
        auto *cr = static_cast<uint8_t *>(p.cr);
        for (unsigned r = 0; r < height; ++r)
            memcpy(addr + r * stride, y + r * p.ystride, width);
        addr += stride * lines;
        for (unsigned r = 0; r < height / 2; ++r) {
            if (p.chroma_step == 2 && cr == cb + 1) {
                memcpy(addr + r * stride, cb + r * p.cstride, width);
                continue;
            }
            for (unsigned c = 0; c < width / 2; ++c) {
                size_t k = r * p.cstride + c * p.chroma_step;
                addr[r * stride + 2*c] = cb[k];
                addr[r * stride + 2*c + 1] = cr[k];
            }
        }
    }
    // The CameraBufferManager's CPU mapping has been released before
    // waiting for either queue. Timestamps are in monotonic microseconds.
    void submit(uint64_t ts)
    {
        CHECK(submitted - received < pool);
        const unsigned i = submitted % pool;
        timestamps[i] = ts;
        if (cameraApp && submitted % interval() == 0)
            set(V4L2_CID_MPEG_VIDEO_FORCE_KEY_FRAME, 0);
        enqueue(input, i, ts);
        if (++submitted == 4) {
            VIO(STREAMON, output.type);
            VIO(STREAMON, input.type);
        }
        if (submitted >= 4) collect();
    }
    void complete(unsigned count)
    {
        CHECK(submitted == count && submitted >= 4);
        while (received < submitted) collect();
        v4l2_encoder_cmd cmd{};
        cmd.cmd = V4L2_ENC_CMD_STOP;
        VIO(ENCODER_CMD, cmd);
        v4l2_plane last{};
        auto b = dequeue(output, last);
        CHECK((b.flags & V4L2_BUF_FLAG_LAST) && !last.bytesused);
        cmd.cmd = V4L2_ENC_CMD_START;
        VIO(ENCODER_CMD, cmd);
        stop(output);
        stop(input);
        CHECK(!close(fd));
        fd = -1;
        checks.verify(width, height, keys);
    }
#undef VIO
};
