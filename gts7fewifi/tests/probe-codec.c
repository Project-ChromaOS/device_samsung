// SPDX-License-Identifier: GPL-2.0-only
// Synthetic in-memory stream. No camera access and no media files.
#include <stdbool.h>
#include <wels/codec_api.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/dma-buf.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define REQUIRE(expr) do { if (!(expr)) { \
    fprintf(stderr, "codec failure line %d: %s (errno=%d)\n", __LINE__, #expr, errno); \
    exit(1); } } while (0)
#define IO(cmd, p) REQUIRE(ioctl(fd, VIDIOC_##cmd, (p)) == 0)
enum { max_buf = 32, frames = 180 };
static const enum v4l2_buf_type in = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
static const enum v4l2_buf_type out = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;

struct packet {
    unsigned char *data;
    unsigned size;
};

struct queue {
    enum v4l2_buf_type type;
    struct packet buf[max_buf];
    unsigned count;
    enum v4l2_memory memory;
    int exported[max_buf];
    int owner;
};

static int64_t micros(void)
{
    struct timespec t;
    REQUIRE(!clock_gettime(CLOCK_MONOTONIC, &t));
    return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

static int open_venus(bool encode)
{
    int fd = open(encode ? "/dev/video-enc0" : "/dev/video-dec0",
                  O_RDWR | O_NONBLOCK | O_CLOEXEC);
    REQUIRE(fd >= 0);
    struct v4l2_capability cap = {0};
    IO(QUERYCAP, &cap);
    REQUIRE(!strcmp((char *)cap.driver, "qcom-venus"));
    REQUIRE(!strcmp((char *)cap.card, encode ? "Qualcomm Venus video encoder" :
                                              "Qualcomm Venus video decoder"));
    REQUIRE(cap.device_caps & V4L2_CAP_VIDEO_M2M_MPLANE);
    return fd;
}

static void allocate(int fd, struct queue *q, unsigned count)
{
    if (!q->memory) q->memory = V4L2_MEMORY_MMAP;
    // Chromium reserves the full set of import indices. Back only the
    // eight input slots that are active concurrently.
    struct v4l2_requestbuffers rb = {
        .count = q->memory == V4L2_MEMORY_DMABUF ? max_buf : count,
        .type = q->type, .memory = q->memory,
    };
    IO(REQBUFS, &rb);
    REQUIRE(rb.count >= count && rb.count <= max_buf);
    if (q->memory == V4L2_MEMORY_DMABUF) REQUIRE(rb.count == max_buf);
    q->count = rb.memory == V4L2_MEMORY_MMAP ? rb.count : count;
    for (unsigned i = 0; i < q->count; i++) {
        struct v4l2_plane plane = {0};
        struct v4l2_buffer b = {
            .index = i, .type = q->type, .memory = q->memory,
            .length = 1, .m.planes = &plane
        };
        IO(QUERYBUF, &b);
        REQUIRE(b.length == 1 && plane.length && plane.length <= (16U << 20));
        q->buf[i].size = plane.length;
        if (q->memory == V4L2_MEMORY_USERPTR) {
            q->buf[i].data = mmap(NULL, plane.length, PROT_READ | PROT_WRITE,
                                  MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
        } else if (q->memory == V4L2_MEMORY_MMAP) {
            q->buf[i].data = mmap(NULL, plane.length, PROT_READ | PROT_WRITE,
                                  MAP_SHARED, fd, plane.m.mem_offset);
        } else {
            struct v4l2_exportbuffer exp = {.type = in, .index = i, .flags = O_RDWR | O_CLOEXEC};
            REQUIRE(!ioctl(q->owner, VIDIOC_EXPBUF, &exp));
            q->exported[i] = exp.fd;
            q->buf[i].data = mmap(NULL, plane.length, PROT_READ | PROT_WRITE, MAP_SHARED, exp.fd, 0);
        }
        REQUIRE(q->buf[i].data != MAP_FAILED);
    }
}

static void release(int fd, const struct queue *q)
{
    IO(STREAMOFF, &q->type);
    for (unsigned i = 0; i < q->count; i++)
        REQUIRE(!munmap(q->buf[i].data, q->buf[i].size));
    if (q->memory == V4L2_MEMORY_DMABUF) {
        for (unsigned i = 0; i < q->count; ++i) REQUIRE(!close(q->exported[i]));
        REQUIRE(!close(q->owner));
    }
}

static void enqueue(int fd, struct queue *q, unsigned index, unsigned used, unsigned n)
{
    REQUIRE(index < q->count && used <= q->buf[index].size);
    struct v4l2_plane plane = {.bytesused = used, .length = q->buf[index].size};
    struct v4l2_buffer b = {
        .index = index, .type = q->type, .memory = q->memory,
        .field = V4L2_FIELD_NONE, .length = 1, .m.planes = &plane
    };
    if (q->memory == V4L2_MEMORY_USERPTR) plane.m.userptr = (uintptr_t)q->buf[index].data;
    if (q->memory == V4L2_MEMORY_DMABUF) plane.m.fd = q->exported[index];
    if (q->type == in) {
        b.timestamp.tv_sec = 1 + n / 30;
        b.timestamp.tv_usec = (n % 30) * 1000000 / 30;
    }
    IO(QBUF, &b);
}

static unsigned dequeue(int fd, struct queue *q, struct packet *p, unsigned n)
{
    struct pollfd f = {.fd = fd, .events = q->type == in ? POLLOUT : POLLIN};
    REQUIRE(poll(&f, 1, 2500) == 1 && (f.revents & f.events));
    struct v4l2_plane plane = {0};
    struct v4l2_buffer b = {
        .type = q->type, .memory = q->memory, .length = 1, .m.planes = &plane
    };
    IO(DQBUF, &b);
    REQUIRE(b.index < q->count && !(b.flags & V4L2_BUF_FLAG_ERROR));
    if (p) {
        REQUIRE(plane.bytesused > plane.data_offset && plane.bytesused <= q->buf[b.index].size);
        p->data = q->buf[b.index].data + plane.data_offset;
        p->size = plane.bytesused - plane.data_offset;
        REQUIRE(b.sequence == n && b.timestamp.tv_sec == 1 + n / 30 &&
                b.timestamp.tv_usec == (n % 30) * 1000000 / 30);
    }
    return b.index;
}

static void ctrl(int fd, unsigned id, int value)
{
    struct v4l2_ext_control c = {.id = id, .value = value};
    struct v4l2_ext_controls cs = {.ctrl_class = V4L2_CTRL_CLASS_MPEG, .count = 1, .controls = &c};
    if (ioctl(fd, VIDIOC_S_EXT_CTRLS, &cs)) {
        fprintf(stderr, "control %#x=%d failed\n", id, value);
        exit(1);
    }
}

static unsigned bar(unsigned width, unsigned n)
{
    return ((n * 3) % (width / 32 - 8)) * 32;
}

/* Use the OpenH264 revision and fixed-slice setup used by Chromium 150.
 * This checks codec throughput, independently of WebCodecs/MediaRecorder. */
static double encode_software(unsigned w, unsigned h, unsigned bitrate, struct packet *saved)
{
    ISVCEncoder *enc = NULL;
    REQUIRE(!WelsCreateSVCEncoder(&enc) && enc);
    SEncParamExt cfg = {0};
    REQUIRE(!(*enc)->GetDefaultParams(enc, &cfg));
    int threads = w >= 1920 ? 8 : 4;
    cfg.iUsageType = CAMERA_VIDEO_REAL_TIME;
    cfg.iMultipleThreadIdc = threads;
    cfg.iComplexityMode = MEDIUM_COMPLEXITY;
    cfg.iPaddingFlag = 0;
    cfg.bEnableDenoise = false;
    cfg.bEnableFrameSkip = false;
    cfg.eSpsPpsIdStrategy = SPS_LISTING;
    cfg.iSpatialLayerNum = cfg.iTemporalLayerNum = 1;
    cfg.fMaxFrameRate = 30;
    cfg.uiIntraPeriod = 30;
    cfg.iPicWidth = w;
    cfg.iPicHeight = h;
    cfg.iRCMode = RC_BITRATE_MODE;
    cfg.iTargetBitrate = bitrate;
    SSpatialLayerConfig *layer = &cfg.sSpatialLayers[0];
    layer->uiProfileIdc = PRO_BASELINE;
    layer->fFrameRate = 30;
    layer->iSpatialBitrate = layer->iMaxSpatialBitrate = bitrate;
    layer->iVideoWidth = w;
    layer->iVideoHeight = h;
    layer->sSliceArgument.uiSliceMode = SM_FIXEDSLCNUM_SLICE;
    layer->sSliceArgument.uiSliceNum = threads;
    REQUIRE(!(*enc)->InitializeExt(enc, &cfg));

    unsigned size = w * h;
    unsigned char *yuv = malloc(size * 3 / 2);
    REQUIRE(yuv);
    memset(yuv + size, 128, size / 2);
    SSourcePicture src = {
        .iColorFormat = videoFormatI420, .iPicWidth = w, .iPicHeight = h,
        .iStride = {w, w / 2, w / 2}, .pData = {yuv, yuv + size, yuv + size + size / 4}
    };
    printf("OpenH264 %ux%u threads=%d bitrate=%u begin\n", w, h, threads, bitrate);
    unsigned bytes = 0, keys = 0, sps = 0, pps = 0;
    int64_t start = micros();
    for (unsigned n = 0; n < frames; ++n) {
        memset(yuv, 16, size);
        for (unsigned y = 0; y < h; ++y)
            memset(yuv + y * w + bar(w, n), 235, 256);
        src.uiTimeStamp = n * 1000 / 30;
        SFrameBSInfo bs = {0};
        REQUIRE(!(*enc)->EncodeFrame(enc, &src, &bs));
        REQUIRE(bs.eFrameType != videoFrameTypeSkip && bs.iFrameSizeInBytes > 0);
        REQUIRE(bs.iFrameSizeInBytes < 2 << 20);
        struct packet *p = &saved[n];
        p->data = malloc(bs.iFrameSizeInBytes);
        REQUIRE(p->data);
        for (int i = 0; i < bs.iLayerNum; ++i) {
            SLayerBSInfo *l = &bs.sLayerInfo[i];
            unsigned len = 0;
            for (int j = 0; j < l->iNalCount; ++j) {
                REQUIRE(l->pNalLengthInByte[j] > 0);
                len += l->pNalLengthInByte[j];
            }
            REQUIRE(p->size + len <= (unsigned)bs.iFrameSizeInBytes);
            memcpy(p->data + p->size, l->pBsBuf, len);
            p->size += len;
        }
        REQUIRE(p->size == (unsigned)bs.iFrameSizeInBytes);
        bytes += p->size;
        unsigned slices = 0, idr = 0;
        for (unsigned j = 3; j < p->size; ++j) {
            if (p->data[j-3] || p->data[j-2] || p->data[j-1] != 1) continue;
            int type = p->data[j] & 31;
            if (type == 7) sps++;
            if (type == 8) pps++;
            if (type == 5) idr++;
            if (type == 1 || type == 5) slices++;
        }
        if (idr) keys++;
        REQUIRE(slices && keys && sps && pps);
    }
    double fps = frames * 1.e6 / (micros() - start);
    printf("OpenH264 %ux%u frames=%u bytes=%u idr=%u sps=%u pps=%u fps=%.2f\n",
           w, h, frames, bytes, keys, sps, pps, fps);
    REQUIRE(!(*enc)->Uninitialize(enc));
    WelsDestroySVCEncoder(enc);
    free(yuv);
    REQUIRE(keys >= 2);
    return fps;
}

static void put_frame(int fd, struct queue *src, unsigned i, unsigned n,
                      const struct v4l2_pix_format_mplane *fmt, unsigned width, unsigned height)
{
    unsigned stride = fmt->plane_fmt[0].bytesperline;
    unsigned ysize = stride * fmt->height;
    unsigned bytes = fmt->plane_fmt[0].sizeimage;
    REQUIRE(stride >= width && stride <= 4096 && fmt->height >= height && fmt->height <= 2160);
    REQUIRE(bytes >= ysize * 3 / 2 && bytes <= src->buf[i].size);
    struct dma_buf_sync sync = {.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE};
    if (src->memory == V4L2_MEMORY_DMABUF)
        REQUIRE(!ioctl(src->exported[i], DMA_BUF_IOCTL_SYNC, &sync));
    unsigned char *p = src->buf[i].data;
    memset(p, 16, ysize);
    memset(p + ysize, 128, bytes - ysize);
    for (unsigned y = 0; y < height; y++)
        memset(p + y * stride + bar(width, n), 235, 256);
    sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE;
    if (src->memory == V4L2_MEMORY_DMABUF)
        REQUIRE(!ioctl(src->exported[i], DMA_BUF_IOCTL_SYNC, &sync));
    enqueue(fd, src, i, ysize * 3 / 2, n);
}

static void drain(int fd, struct queue *dst)
{
    struct v4l2_encoder_cmd cmd = {.cmd = V4L2_ENC_CMD_STOP};
    IO(TRY_ENCODER_CMD, &cmd);
    IO(ENCODER_CMD, &cmd);
    struct pollfd pfd = {.fd = fd, .events = POLLIN};
    REQUIRE(poll(&pfd, 1, 2500) == 1 && (pfd.revents & POLLIN));
    struct v4l2_plane plane = {0};
    struct v4l2_buffer b = {.type = dst->type, .memory = V4L2_MEMORY_MMAP,
                             .length = 1, .m.planes = &plane};
    IO(DQBUF, &b);
    REQUIRE(b.index < dst->count && b.flags & V4L2_BUF_FLAG_LAST);
    REQUIRE(!(b.flags & V4L2_BUF_FLAG_ERROR) && plane.bytesused == 0);
    cmd.cmd = V4L2_ENC_CMD_START;
    IO(ENCODER_CMD, &cmd);
    enqueue(fd, dst, b.index, 0, 0);
}

static void encode_venus(unsigned w, unsigned h, unsigned bitrate, struct packet *saved)
{
    int fd = open_venus(true);
    struct queue src = {.type = in}, dst = {.type = out};
    src.memory = w == 1280 ? V4L2_MEMORY_USERPTR : V4L2_MEMORY_DMABUF;
    // Match Chromium's coded CAPTURE setup, then negotiate NV12 with a crop.
    struct v4l2_format fmt = {.type = out, .fmt.pix_mp = {
        .pixelformat = V4L2_PIX_FMT_H264, .num_planes = 1,
        .plane_fmt[0].sizeimage = 2U << 20,
    }};
    IO(S_FMT, &fmt);
    REQUIRE(fmt.fmt.pix_mp.pixelformat == V4L2_PIX_FMT_H264);
    fmt = (struct v4l2_format){.type = in, .fmt.pix_mp = {
        .width = w, .height = h, .pixelformat = V4L2_PIX_FMT_NV12,
        .field = V4L2_FIELD_NONE, .num_planes = 1
    }};
    IO(S_FMT, &fmt);
    REQUIRE(fmt.fmt.pix_mp.pixelformat == V4L2_PIX_FMT_NV12 && fmt.fmt.pix_mp.num_planes == 1);
    struct v4l2_selection sel = {
        .type = V4L2_BUF_TYPE_VIDEO_OUTPUT, .target = V4L2_SEL_TGT_CROP, .r = {0, 0, w, h}
    };
    IO(S_SELECTION, &sel);
    REQUIRE(sel.r.width == w && sel.r.height == h);
    ctrl(fd, V4L2_CID_MPEG_VIDEO_BITRATE_MODE, V4L2_MPEG_VIDEO_BITRATE_MODE_VBR);
    ctrl(fd, V4L2_CID_MPEG_VIDEO_FRAME_RC_ENABLE, 1);
    ctrl(fd, V4L2_CID_MPEG_VIDEO_H264_PROFILE, V4L2_MPEG_VIDEO_H264_PROFILE_HIGH);
    ctrl(fd, V4L2_CID_MPEG_VIDEO_H264_ENTROPY_MODE, V4L2_MPEG_VIDEO_H264_ENTROPY_MODE_CABAC);
    ctrl(fd, V4L2_CID_MPEG_VIDEO_H264_LEVEL, V4L2_MPEG_VIDEO_H264_LEVEL_4_0);
    ctrl(fd, V4L2_CID_MPEG_VIDEO_B_FRAMES, 0);
    ctrl(fd, V4L2_CID_MPEG_VIDEO_HEADER_MODE, V4L2_MPEG_VIDEO_HEADER_MODE_JOINED_WITH_1ST_FRAME);
    // Keep periodic intra frames out of the way of explicit key requests.
    ctrl(fd, V4L2_CID_MPEG_VIDEO_H264_I_PERIOD, 0);
    ctrl(fd, V4L2_CID_MPEG_VIDEO_GOP_SIZE, 65535);
    ctrl(fd, V4L2_CID_MPEG_VIDEO_BITRATE, bitrate);
    struct v4l2_streamparm parm = {.type = in, .parm.output.timeperframe = {1, 30}};
    IO(S_PARM, &parm);
    printf("encode %ux%u stride=%u padded=%u bitrate=%u start\n", w, h,
           fmt.fmt.pix_mp.plane_fmt[0].bytesperline, fmt.fmt.pix_mp.height, bitrate);
    if (src.memory == V4L2_MEMORY_DMABUF) {
        // Export memory from an independent queue, with no DMA heap access.
        src.owner = open_venus(true);
        struct v4l2_format raw = fmt;
        REQUIRE(!ioctl(src.owner, VIDIOC_S_FMT, &raw));
        REQUIRE(raw.fmt.pix_mp.plane_fmt[0].sizeimage >= fmt.fmt.pix_mp.plane_fmt[0].sizeimage);
        struct v4l2_requestbuffers rb = {.count = 8, .type = in, .memory = V4L2_MEMORY_MMAP};
        REQUIRE(!ioctl(src.owner, VIDIOC_REQBUFS, &rb) && rb.count >= 8);
    }
    allocate(fd, &src, 8);
    allocate(fd, &dst, 8);
    for (unsigned i = 0; i < dst.count; i++) enqueue(fd, &dst, i, 0, 0);
    for (unsigned i = 0; i < src.count; i++) put_frame(fd, &src, i, i, &fmt.fmt.pix_mp, w, h);
    int64_t start = micros();
    IO(STREAMON, &dst.type);
    IO(STREAMON, &src.type);
    unsigned bytes = 0, idr = 0, sps = 0, pps = 0;
    for (unsigned n = 0; n < frames; n++) {
        struct packet p;
        unsigned i = dequeue(fd, &dst, &p, n);
        bytes += p.size;
        unsigned slices = 0, key = 0;
        for (unsigned j = 3; j < p.size; ++j) {
            if (p.data[j-3] || p.data[j-2] || p.data[j-1] != 1) continue;
            int type = p.data[j] & 31;
            if (type == 7) sps++;
            if (type == 8) pps++;
            if (type == 5) key++;
            if (type == 1 || type == 5) slices++;
        }
        REQUIRE(slices && !!key == (n % 30 == 0));
        if (key) idr++;
        REQUIRE(sps == idr && pps == idr);
        saved[n].size = p.size;
        saved[n].data = malloc(p.size);
        REQUIRE(saved[n].data);
        memcpy(saved[n].data, p.data, p.size);
        enqueue(fd, &dst, i, 0, 0);
        unsigned next = n + src.count;
        if (next < frames) {
            unsigned index = dequeue(fd, &src, NULL, 0);
            if (next % 30 == 0) ctrl(fd, V4L2_CID_MPEG_VIDEO_FORCE_KEY_FRAME, 0);
            put_frame(fd, &src, index, next, &fmt.fmt.pix_mp, w, h);
        }
    }
    double fps = frames * 1.e6 / (micros() - start);
    printf("Venus encode %ux%u frames=%u bytes=%u idr=%u sps=%u pps=%u fps=%.2f\n",
           w, h, frames, bytes, idr, sps, pps, fps);
    drain(fd, &dst);
    release(fd, &dst);
    release(fd, &src);
    REQUIRE(!close(fd));
    REQUIRE(idr == 6 && sps == 6 && pps == 6 && fps >= 30);
    printf("PASS Venus %s forced IDR, drain and restart\n",
           src.memory == V4L2_MEMORY_USERPTR ? "USERPTR" : "DMABUF");
}

static void decode(unsigned w, unsigned h, const struct packet *saved, const char *encoder)
{
    int fd = open_venus(false);
    struct queue src = {.type = in}, dst = {.type = out};
    struct v4l2_event_subscription sub = {.type = V4L2_EVENT_SOURCE_CHANGE};
    IO(SUBSCRIBE_EVENT, &sub);
    struct v4l2_format fmt = {.type = in, .fmt.pix_mp = {
        .width = w, .height = h, .pixelformat = V4L2_PIX_FMT_H264,
        .field = V4L2_FIELD_NONE, .num_planes = 1
    }};
    IO(S_FMT, &fmt);
    REQUIRE(fmt.fmt.pix_mp.pixelformat == V4L2_PIX_FMT_H264);
    allocate(fd, &src, 8);
    for (unsigned i = 0; i < 8; i++) {
        REQUIRE(saved[i].size <= src.buf[i].size);
        memcpy(src.buf[i].data, saved[i].data, saved[i].size);
        enqueue(fd, &src, i, saved[i].size, i);
    }
    IO(STREAMON, &src.type);
    struct pollfd pollfd = {.fd = fd, .events = POLLPRI};
    REQUIRE(poll(&pollfd, 1, 2500) == 1 && pollfd.revents & POLLPRI);
    struct v4l2_event event = {0};
    IO(DQEVENT, &event);
    REQUIRE(event.type == V4L2_EVENT_SOURCE_CHANGE);
    fmt = (struct v4l2_format){.type = out};
    IO(G_FMT, &fmt);
    struct v4l2_selection sel = {
        .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .target = V4L2_SEL_TGT_COMPOSE
    };
    IO(G_SELECTION, &sel);
    printf("source %ux%u padded=%ux%u crop=%ux%u\n", w, h,
           fmt.fmt.pix_mp.width, fmt.fmt.pix_mp.height, sel.r.width, sel.r.height);
    REQUIRE(sel.r.width == w && sel.r.height == h && !sel.r.top && !sel.r.left);
    fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
    IO(S_FMT, &fmt);
    unsigned stride = fmt.fmt.pix_mp.plane_fmt[0].bytesperline;
    REQUIRE(fmt.fmt.pix_mp.pixelformat == V4L2_PIX_FMT_NV12 && stride >= w && stride <= 4096);
    sel.r = (struct v4l2_rect){0};
    IO(G_SELECTION, &sel);
    printf("decode %ux%u stride=%u crop=%ux%u\n", w, h, stride, sel.r.width, sel.r.height);
    REQUIRE(sel.r.width == w && sel.r.height == h && !sel.r.top && !sel.r.left);
    allocate(fd, &dst, 12);
    for (unsigned i = 0; i < dst.count; i++) enqueue(fd, &dst, i, 0, 0);
    int64_t start = micros();
    IO(STREAMON, &dst.type);
    for (unsigned n = 0; n < frames - 8; n++) {
        struct packet p;
        unsigned i = dequeue(fd, &dst, &p, n);
        REQUIRE(p.size >= stride * h);
        unsigned left = bar(w, n);
        for (unsigned y = 8; y < h; y += 16)
            for (unsigned x = 8; x < w; x += 16) {
                unsigned value = p.data[y * stride + x];
                REQUIRE(x >= left && x < left + 256 ? value >= 222 : value <= 29);
            }
        enqueue(fd, &dst, i, 0, 0);
        i = dequeue(fd, &src, NULL, 0);
        REQUIRE(saved[n+8].size <= src.buf[i].size);
        memcpy(src.buf[i].data, saved[n+8].data, saved[n+8].size);
        enqueue(fd, &src, i, saved[n+8].size, n+8);
    }
    double fps = (frames - 8) * 1.e6 / (micros() - start);
    release(fd, &dst);
    release(fd, &src);
    REQUIRE(!close(fd));
    printf("Venus %ux%u verified=%u fps=%.2f\n", w, h, frames - 8, fps);
    REQUIRE(fps >= 30);
    printf("PASS %s to Venus %ux%u moving bars, timestamps and crop\n", encoder, w, h);
}

int main(void)
{
    setbuf(stdout, NULL);
    REQUIRE(geteuid() != 0);
    for (int i = 0; i < 2; ++i) {
        unsigned w = i ? 1920 : 1280, h = i ? 1080 : 720;
        struct packet saved[frames] = {0};
        double fps = encode_software(w, h, i ? 12000000 : 8000000, saved);
        decode(w, h, saved, "OpenH264");
        for (unsigned n = 0; n < frames; ++n) free(saved[n].data);
        // ARC publishes 720p30 only. Report 1080p headroom separately.
        if (fps < 30) printf("Below 30 fps on software encode at %ux%u\n", w, h);
        if (w == 1280) REQUIRE(fps >= 30);
        memset(saved, 0, sizeof(saved));
        encode_venus(w, h, i ? 12000000 : 8000000, saved);
        decode(w, h, saved, "Venus");
        for (unsigned n = 0; n < frames; ++n) free(saved[n].data);
    }
    return 0;
}
