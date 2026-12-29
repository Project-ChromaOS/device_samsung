// SPDX-License-Identifier: GPL-2.0-only
// SM7325 camera route. Only touch the links for the selected sensor.
#include "capture.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/media.h>
#include <linux/v4l2-subdev.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>

namespace t733 {

int64_t monotonic_ns()
{
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static int xioctl(int fd, unsigned long cmd, void *arg)
{
    int ret;
    do ret = ioctl(fd, cmd, arg); while (ret < 0 && errno == EINTR);
    return ret < 0 ? -errno : 0;
}

struct Route {
    media_entity_desc camera[2], phy[2], csid, vfe, video, lens;
};

static int openGraph(Route *route)
{
    for (int i = 0; i < 32; ++i) {
        char path[32];
        snprintf(path, sizeof(path), "/dev/media%d", i);
        int fd = open(path, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) continue;
        media_device_info info{};
        if (xioctl(fd, MEDIA_IOC_DEVICE_INFO, &info) ||
            strcmp(info.driver, "qcom-camss")) {
            close(fd);
            continue;
        }
        media_entity_desc e{};
        for (int j = 0; j < 256; ++j) {
            e.id |= MEDIA_ENT_ID_FLAG_NEXT;
            if (xioctl(fd, MEDIA_IOC_ENUM_ENTITIES, &e)) break;
            e.name[sizeof(e.name) - 1] = 0;
            for (int n = 0; n < 2; ++n) {
                size_t len = strlen(sensors[n].name);
                if (!strncmp(e.name, sensors[n].name, len) && e.name[len] == ' ')
                    route->camera[n] = e;
                if (!strcmp(e.name, sensors[n].phy)) route->phy[n] = e;
            }
            if (!strcmp(e.name, "msm_csid0")) route->csid = e;
            if (!strcmp(e.name, "msm_vfe0_rdi0")) route->vfe = e;
            if (!strcmp(e.name, "msm_vfe0_video0")) route->video = e;
            if (e.type == MEDIA_ENT_F_LENS && !strncmp(e.name, "dw9808 ", 7))
                route->lens = e;
        }
        if (route->csid.id && route->vfe.id && route->video.id) return fd;
        close(fd);
        return -ENODEV;
    }
    return -ENODEV;
}

int Capture::detect(bool *focus)
{
    if (focus) *focus = false;
    Route route{};
    int fd = openGraph(&route);
    if (fd < 0) return 0;
    close(fd);
    if (focus) *focus = route.lens.id && route.lens.dev.major;
    return (route.camera[0].id && route.phy[0].id ? 1 : 0) |
           (route.camera[1].id && route.phy[1].id ? 2 : 0);
}

static int openNode(const media_entity_desc &e, bool video = false)
{
    if (!e.id) return -ENODEV;
    for (int i = 0; i < 128; ++i) {
        char path[64];
        snprintf(path, sizeof(path), "/dev/%s%d", video ? "video" : "v4l-subdev", i);
        struct stat st{};
        if (stat(path, &st) || !S_ISCHR(st.st_mode) ||
            st.st_rdev != makedev(e.dev.major, e.dev.minor)) continue;
        int fd = open(path, O_CLOEXEC | O_RDWR | O_NOFOLLOW | (video ? O_NONBLOCK : 0));
        return fd < 0 ? -errno : fd;
    }
    return -ENODEV;
}

static int setLink(int fd, unsigned source, unsigned sink, bool on)
{
    media_link_desc l{};
    l.source.entity = source;
    l.source.index = 1;
    l.source.flags = MEDIA_PAD_FL_SOURCE;
    l.sink.entity = sink;
    l.sink.flags = MEDIA_PAD_FL_SINK;
    l.flags = on ? MEDIA_LNK_FL_ENABLED : 0;
    return xioctl(fd, MEDIA_IOC_SETUP_LINK, &l);
}

static int setFormat(int fd, int pad, Mode mode)
{
    v4l2_subdev_format f{};
    f.which = V4L2_SUBDEV_FORMAT_ACTIVE;
    f.pad = pad;
    f.format.width = mode.w;
    f.format.height = mode.h;
    f.format.field = V4L2_FIELD_NONE;
    f.format.code = MEDIA_BUS_FMT_SRGGB10_1X10;
    int ret = xioctl(fd, VIDIOC_SUBDEV_S_FMT, &f);
    if (ret) return ret;
    return f.format.width == mode.w && f.format.height == mode.h &&
           f.format.code == MEDIA_BUS_FMT_SRGGB10_1X10 ? 0 : -EINVAL;
}

static int setControl(int fd, uint32_t id, int value)
{
    v4l2_control ctrl{};
    ctrl.id = id;
    ctrl.value = value;
    return xioctl(fd, VIDIOC_S_CTRL, &ctrl);
}

int Capture::setFocus(int position)
{
    if (!hasLens()) return -ENODEV;
    if (position < far || position > near) return -ERANGE;
    if (position == focus) return 0;
    int ret = setControl(lens, V4L2_CID_FOCUS_ABSOLUTE, position);
    if (!ret) focus = position;
    return ret;
}

int Capture::setExposure(int lines, int analogue)
{
    const Sensor &s = sensors[sensor_id];
    if (lines > max_exposure) lines = max_exposure;
    if (lines < s.exposure_step) lines = s.exposure_step;
    lines -= lines % s.exposure_step;
    if (analogue < 0 || analogue > s.max_gain) return -EINVAL;
    if (lines != exposure) {
        int ret = setControl(sensor, V4L2_CID_EXPOSURE, lines);
        if (ret) return ret;
        exposure = lines;
    }
    if (analogue != gain) {
        int ret = setControl(sensor, V4L2_CID_ANALOGUE_GAIN, analogue);
        if (ret) return ret;
        gain = analogue;
    }
    return 0;
}

static int configureSubdev(const media_entity_desc &e, bool setSource, Mode mode)
{
    int fd = openNode(e);
    if (fd < 0) return fd;
    int ret = setFormat(fd, 0, mode);
    if (!ret && setSource) ret = setFormat(fd, 1, mode);
    close(fd);
    return ret;
}

CaptureState Capture::state() const
{
    if (!streaming) return {};
    return {exposure * mode.line_ns, gain, focus, far, near};
}

int Capture::start(unsigned id, bool bars, Readout type, CaptureState saved, bool continuous_full)
{
    if (id > 1 || media >= 0) return -EINVAL;
    mode = readout(id, type);
    if (!mode.w || !mode.h) return -EINVAL;
    if (!saved.valid()) saved = {10000000, sensors[id].unity_gain};
    int ret = setup(id, bars, saved, continuous_full && type == Readout::full);
    if (ret) stop();
    return ret;
}

int Capture::switchMode(Readout type)
{
    if (!streaming) return -ENODEV;
    const unsigned id = sensor_id;
    const Mode next = readout(id, type);
    if (!next.w || !next.h) return -EINVAL;
    if (mode == next) return 0;

    // Hold the VCM open so that a still capture does not park the lens.
    // Exposure time, not the number of rows, must survive the mode change.
    const CaptureState saved = state();
    const bool bars = test_pattern;
    releaseGraph(true);
    mode = next;
    int ret = setup(id, bars, saved, false);
    if (ret) stop();
    return ret;
}

#define CHECK_IO(expr) do { int result = (expr); if (result < 0) { \
    fprintf(stderr, "T733 camera %s failed (%d)\n", #expr, result); \
    return result; } } while (0)

int Capture::setup(unsigned id, bool bars, CaptureState saved, bool continuous_full)
{
    Route route{};
    sensor_id = id;
    const Sensor &s = sensors[id];
    media = openGraph(&route);
    CHECK_IO(media);
    if (!route.phy[id].id || !route.camera[id].id) return -ENODEV;
    // Both cameras share CSID0 and VFE0. The module admits a single open.
    if (route.phy[1-id].id)
        CHECK_IO(setLink(media, route.phy[1-id].id, route.csid.id, false));
    unsigned upstream[] = {route.phy[id].id, route.csid.id};
    unsigned downstream[] = {route.csid.id, route.vfe.id};
    for (int i = 0; i < 2; ++i) {
        CHECK_IO(setLink(media, upstream[i], downstream[i], true));
        src[i] = upstream[i];
        dst[i] = downstream[i];
    }
    sensor = openNode(route.camera[id]);
    CHECK_IO(sensor);
    CHECK_IO(setFormat(sensor, 0, mode));
    CHECK_IO(configureSubdev(route.phy[id], false, mode));
    CHECK_IO(configureSubdev(route.csid, true, mode));
    CHECK_IO(configureSubdev(route.vfe, false, mode));
    CHECK_IO(setControl(sensor, V4L2_CID_TEST_PATTERN, bars ? s.pattern : 0));
    test_pattern = bars;
    // Unity is 0x01:0x00 in GC5035 registers 0xb1/0xb2 (Q6 in V4L2).
    CHECK_IO(setControl(sensor, V4L2_CID_DIGITAL_GAIN, id ? 64 : 256));
    CHECK_IO(setControl(sensor, V4L2_CID_VBLANK, mode.frame_lines - int(mode.h)));
    v4l2_queryctrl exp{};
    exp.id = V4L2_CID_EXPOSURE;
    CHECK_IO(xioctl(sensor, VIDIOC_QUERYCTRL, &exp));
    max_exposure = exp.maximum;
    exposure = gain = -1;
    CHECK_IO(setExposure((saved.exposure_ns + mode.line_ns / 2) / mode.line_ns, saved.gain));

    // Only a rear capture request may power the lens. The driver exposes
    // the two factory endpoints in DAC units and verifies every command.
    int64_t settle = 0;
    if (id == 0 && route.lens.id && !hasLens()) {
        lens = openNode(route.lens);
        if (lens >= 0) {
            v4l2_queryctrl q{};
            q.id = V4L2_CID_FOCUS_ABSOLUTE;
            if (!xioctl(lens, VIDIOC_QUERYCTRL, &q) && q.minimum > 0 &&
                q.minimum < q.maximum && q.maximum <= 1023 && q.step == 1) {
                far = q.minimum;
                near = q.maximum;
                focus = -1;
                bool resume = saved.far == far && saved.near == near &&
                              saved.focus >= far && saved.focus <= near;
                if (!setFocus(resume ? saved.focus : far) && resume)
                    settle = monotonic_ns() + lens_settle_ns;
            }
            if (focus < 1) {
                close(lens);
                lens = -1;
            }
        }
        if (lens < 0) fprintf(stderr, "T733 lens unavailable, using fixed focus\n");
    }

    video = openNode(route.video, true);
    CHECK_IO(video);
    v4l2_format f{};
    f.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    auto &pix = f.fmt.pix_mp;
    pix.width = mode.w;
    pix.height = mode.h;
    pix.field = V4L2_FIELD_NONE;
    pix.pixelformat = V4L2_PIX_FMT_SRGGB10P;
    pix.num_planes = 1;
    CHECK_IO(xioctl(video, VIDIOC_S_FMT, &f));
    stride = pix.plane_fmt[0].bytesperline;
    if (pix.width != mode.w || pix.height != mode.h || pix.num_planes != 1 ||
        pix.pixelformat != V4L2_PIX_FMT_SRGGB10P || stride < mode.w * 5 / 4 ||
        stride > 8192) return -EINVAL;

    v4l2_requestbuffers req{};
    req.type = f.type;
    req.memory = V4L2_MEMORY_MMAP;
    // CAMSS maintains two active VFE buffers. Continuous full-width
    // capture needs those in addition to the four queued Camera3 frames
    // during a transient ISP backlog. Keep the smaller allocation for
    // one-shot full resolution and binned preview.
    const unsigned wanted = continuous_full ? max_raw_buffers : min_raw_buffers;
    req.count = wanted;
    int allocation = xioctl(video, VIDIOC_REQBUFS, &req);
    if (allocation == -ENOMEM && continuous_full) {
        req.count = min_raw_buffers;
        allocation = xioctl(video, VIDIOC_REQBUFS, &req);
    }
    CHECK_IO(allocation);
    if (req.count < min_raw_buffers) return -ENOMEM;
    buffer_count = req.count < wanted ? req.count : wanted;
    for (unsigned i = 0; i < buffer_count; ++i) {
        v4l2_buffer b{};
        v4l2_plane plane{};
        b.type = f.type;
        b.memory = V4L2_MEMORY_MMAP;
        b.index = i;
        b.m.planes = &plane;
        b.length = 1;
        CHECK_IO(xioctl(video, VIDIOC_QUERYBUF, &b));
        if (plane.length < stride * mode.h) return -EIO;
        void *addr = mmap(nullptr, plane.length, PROT_READ | PROT_WRITE, MAP_SHARED,
                          video, plane.m.mem_offset);
        if (addr == MAP_FAILED) return -errno;
        buffers[i] = {addr, plane.length};
        CHECK_IO(queue(i));
    }
    // Resume can be followed immediately by a still request. The first
    // exposure must start after the restored lens has had time to settle.
    if (settle > monotonic_ns()) {
        timespec deadline{settle / 1000000000, settle % 1000000000};
        int ret;
        do ret = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &deadline, nullptr);
        while (ret == EINTR);
        if (ret) return -ret;
    }
    unsigned type = f.type;
    CHECK_IO(xioctl(video, VIDIOC_STREAMON, &type));
    streaming = true;
    return 0;
}
#undef CHECK_IO

int Capture::queue(unsigned index)
{
    v4l2_buffer b{};
    v4l2_plane plane{};
    b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    b.memory = V4L2_MEMORY_MMAP;
    b.length = 1;
    b.m.planes = &plane;
    b.index = index;
    return xioctl(video, VIDIOC_QBUF, &b);
}

int Capture::read(RawFrame *frame)
{
    if (!streaming) return -ENODEV;
    pollfd p{video, POLLIN, 0};
    for (int tries = 0; tries < 4; ++tries) {
        int ready = poll(&p, 1, 800);
        if (ready < 0 && errno == EINTR) continue;
        if (ready <= 0) return ready ? -errno : -ETIMEDOUT;
        if (!(p.revents & POLLIN)) return -EIO;
        v4l2_buffer b{};
        v4l2_plane plane{};
        b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        b.memory = V4L2_MEMORY_MMAP;
        b.length = 1;
        b.m.planes = &plane;
        int ret = xioctl(video, VIDIOC_DQBUF, &b);
        if (ret == -EAGAIN) continue;
        if (ret) return ret;
        if (b.index >= buffer_count) return -EIO;
        if (b.flags & V4L2_BUF_FLAG_ERROR || plane.bytesused > buffers[b.index].len ||
            plane.data_offset > plane.bytesused ||
            plane.bytesused - plane.data_offset < stride * mode.h) {
            if (queue(b.index)) return -EIO;
            continue;
        }
        frame->data = static_cast<const uint8_t *>(buffers[b.index].addr) + plane.data_offset;
        frame->stride = stride;
        frame->w = mode.w;
        frame->h = mode.h;
        frame->sequence = b.sequence;
        frame->index = b.index;
        frame->timestamp = b.timestamp.tv_sec * 1000000000LL + b.timestamp.tv_usec * 1000;
        if (!frame->timestamp || !(b.flags & V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC))
            frame->timestamp = monotonic_ns();
        return 0;
    }
    return -EIO;
}

int Capture::release(const RawFrame &frame)
{
    return frame.index < buffer_count && streaming ? queue(frame.index) : -EINVAL;
}

void Capture::stop()
{
    releaseGraph(false);
}

void Capture::releaseGraph(bool keep_lens)
{
    if (streaming) {
        unsigned type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        xioctl(video, VIDIOC_STREAMOFF, &type);
        streaming = false;
    }
    for (auto &buf : buffers) {
        if (buf.addr) munmap(buf.addr, buf.len);
        buf = {};
    }
    buffer_count = 0;
    if (video >= 0) close(video);
    video = -1;
    if (!keep_lens) {
        if (hasLens()) close(lens);
        lens = -1;
        far = near = focus = 0;
    }
    if (sensor >= 0 && test_pattern) setControl(sensor, V4L2_CID_TEST_PATTERN, 0);
    if (sensor >= 0) close(sensor);
    sensor = -1;
    test_pattern = false;
    for (int i = 1; i >= 0; --i) {
        if (src[i]) setLink(media, src[i], dst[i], false);
        src[i] = dst[i] = 0;
    }
    if (media >= 0) close(media);
    media = sensor_id = -1;
}

} // namespace t733
