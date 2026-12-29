// SPDX-License-Identifier: GPL-2.0-only
// SM-T733 sensor client. QMI SSC (400) and sns_client.proto over QRTR.
#define _GNU_SOURCE
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/qrtr.h>
#include <math.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

struct span {
    const uint8_t *p;
    size_t len;
};

struct uid {
    uint64_t lo, hi;
};

struct sensor {
    const char *name;
    struct uid id;
    unsigned int count;
    int fd;
    uint32_t kind;
    int64_t last;
    int64_t requested;
};

struct ssc_sample {
    uint32_t kind;
    int32_t value[3];
};

static int bridge = -1;
static bool fatal;

static const struct uid lookup = { 0xababababababababULL, 0xababababababababULL };
static struct sockaddr_qrtr endpoint = { .sq_family = AF_QIPCRTR };

static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_BOOTTIME, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int lookup_ssc(void)
{
    int fd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    struct sockaddr_qrtr addr;
    socklen_t len = sizeof(addr);
    struct qrtr_ctrl_pkt pkt = { .cmd = htole32(QRTR_TYPE_NEW_LOOKUP) };
    struct pollfd p = { .fd = fd, .events = POLLIN };
    int ret = -1;
    if (fd < 0) return -1;
    if (getsockname(fd, (void *)&addr, &len)) goto out;
    addr.sq_port = QRTR_PORT_CTRL;
    pkt.server.service = htole32(400);
    if (sendto(fd, &pkt, sizeof(pkt), 0, (void *)&addr, len) != sizeof(pkt)) goto out;
    for (int i = 0; i < 128 && poll(&p, 1, 800) > 0; i++) {
        if (recv(fd, &pkt, sizeof(pkt), 0) != sizeof(pkt)) continue;
        if (le32toh(pkt.cmd) != QRTR_TYPE_NEW_SERVER) continue;
        if (!pkt.server.node && !pkt.server.port) break;
        if (le32toh(pkt.server.service) != 400) continue;
        endpoint.sq_node = le32toh(pkt.server.node);
        endpoint.sq_port = le32toh(pkt.server.port);
        ret = 0;
        break;
    }
out:
    close(fd);
    return ret;
}

static unsigned int get16(const uint8_t *p)
{
    return p[0] | (unsigned int)p[1] << 8;
}

/* All outbound protobuf lengths are bounded below 128. */
static int request(struct sensor *s, bool discover)
{
    const struct uid *uid = discover ? &lookup : &s->id;
    size_t n = strlen(s->name);
    if (!n || n > 48) return -1;
    uint8_t q[160] = {
        0, discover ? 1 : 2, 0, 0x20, 0, 0, 0,
        1, 0, 0, 0, 0,
        0x0a, 18, 0x09, 0,0,0,0,0,0,0,0, 0x11, 0,0,0,0,0,0,0,0,
        0x15, discover ? 0 : 1, 2, 0, 0,
        0x1a, 4, 8, 1, 16, 0,
        0x22, 0, 0x12, 0,
    };
    uint64_t lo = htole64(uid->lo), hi = htole64(uid->hi);
    memcpy(q + 15, &lo, 8);
    memcpy(q + 24, &hi, 8);
    uint8_t *payload = q + 47;
    if (discover) {
        payload[0] = 10;
        payload[1] = n;
        memcpy(payload + 2, s->name, n);
        memcpy(payload + 2 + n, (uint8_t[]){16, 0, 24, 1}, 4);
        n += 6;
    } else {
        memcpy(payload, (uint8_t[]){13, 0, 0, 0xc8, 0x41}, 5); // 25 Hz
        n = 5;
    }
    q[44] = n + 2;
    q[46] = n;
    memcpy(payload + n, (uint8_t[]){0x10, 1, 0, 1}, 4);
    size_t size = 47 + n + 4;
    q[5] = size - 7;
    q[8] = size - 14;
    q[10] = size - 16;
    return sendto(s->fd, q, size, 0, (void *)&endpoint, sizeof(endpoint)) == (ssize_t)size ? 0 : -1;
}

static bool varint(struct span *s, uint64_t *out)
{
    *out = 0;
    for (int shift = 0; shift <= 63 && s->len; shift += 7) {
        uint8_t b = *s->p++;
        s->len--;
        if (shift == 63 && b > 1) return false;
        *out |= (uint64_t)(b & 127) << shift;
        if (!(b & 128)) return true;
    }
    return false;
}

static unsigned int next(struct span *s, struct span *value)
{
    uint64_t tag, n;
    const uint8_t *start;
    if (!varint(s, &tag) || !tag || tag > UINT32_MAX) return 0;
    switch (tag & 7) {
    case 0:
        start = s->p;
        if (!varint(s, &n)) return 0;
        *value = (struct span){ start, s->p - start };
        return tag;
    case 1: n = 8; break;
    case 2: if (!varint(s, &n)) return 0; break;
    case 5: n = 4; break;
    default: return 0;
    }
    if (n > s->len) return 0;
    *value = (struct span){ s->p, n };
    s->p += n;
    s->len -= n;
    return tag;
}

static struct span field(struct span s, unsigned int wanted)
{
    struct span val;
    unsigned int tag;
    while ((tag = next(&s, &val)))
        if (tag == wanted) return val;
    return (struct span){0};
}

static uint64_t fixed(struct span s, unsigned int tag)
{
    struct span v = field(s, tag);
    uint64_t n = 0;
    if (v.len > 8) return 0;
    for (unsigned int i = 0; i < v.len; i++) n |= (uint64_t)v.p[i] << (8 * i);
    return n;
}

static struct uid decode_uid(struct span s)
{
    return (struct uid){ fixed(s, 9), fixed(s, 17) };
}

static void sample(struct sensor *s, struct span payload)
{
    unsigned int tag, n = 0;
    float data[4] = {0};
    struct span v;
    while ((tag = next(&payload, &v))) {
        if (tag != 13 && tag != 10) continue;
        while (v.len >= 4 && n < 4) {
            uint32_t bits;
            memcpy(&bits, v.p, 4);
            bits = le32toh(bits);
            memcpy(data + n, &bits, 4);
            if (!isfinite(data[n])) return;
            n++;
            v.p += 4;
            v.len -= 4;
        }
    }
    if (!n) return;
    if (bridge >= 0) {
        struct ssc_sample report = { .kind = s->kind };
        double scale = s->kind < 2 ? 1000000. : s->kind == 2 ? 1000. : 1.;
        unsigned int channels = s->kind == 3 ? 1 : 3;
        if (n < channels) return;
        for (unsigned int i = 0; i < channels; i++) {
            double raw = data[i] * scale;
            if (raw < INT32_MIN || raw > INT32_MAX) return;
            report.value[i] = (int32_t)raw;
        }
        s->last = now_ms();
        if (write(bridge, &report, sizeof(report)) != sizeof(report)) {
            if (errno == EBUSY || errno == ENOSPC || errno == EAGAIN) return;
            perror("SSC bridge");
            fatal = true;
        } else if (!s->count++) {
            printf("SSC online %s\n", s->name);
        }
        return;
    }
    if (s->count++ < 2)
        printf("sample %s n=%u %.4g %.4g %.4g\n", s->name, n, data[0], data[1], data[2]);
}

static void indication(struct sensor *s, struct span packet)
{
    struct uid source = decode_uid(field(packet, 10));
    struct span event;
    unsigned int tag;
    while ((tag = next(&packet, &event))) {
        if (tag != 18) continue;
        uint64_t id = fixed(event, 13);
        struct span payload = field(event, 26);
        if (source.lo == lookup.lo && source.hi == lookup.hi && id == 768) {
            struct span name = field(payload, 10);
            struct uid uid = decode_uid(field(payload, 18));
            if (name.len && !name.p[name.len - 1]) name.len--;
            if (name.len != strlen(s->name) || memcmp(name.p, s->name, name.len)) continue;
            if (bridge < 0) printf("discover %s available=%d\n", s->name, !!(uid.lo | uid.hi));
            if (!(uid.lo | uid.hi) || s->id.lo || s->id.hi) continue;
            s->id = uid;
            if (strcmp(s->name, "registry") && request(s, false)) perror("stream");
        } else if (id == 1025 && source.lo == s->id.lo && source.hi == s->id.hi) {
            sample(s, payload);
        } else if (!s->count) {
            printf("event %s id=%llu len=%zu\n", s->name, (unsigned long long)id, payload.len);
        }
    }
}

static void receive(struct sensor *s)
{
    uint8_t buf[65536];
    struct sockaddr_qrtr src;
    socklen_t len = sizeof(src);
    ssize_t n = recvfrom(s->fd, buf, sizeof(buf), 0, (void *)&src, &len);
    if (n < 7 || len != sizeof(src) || src.sq_node != endpoint.sq_node ||
        src.sq_port != endpoint.sq_port || get16(buf + 5) != n - 7) return;
    unsigned int msg = get16(buf + 3);
    for (size_t at = 7; at + 3 <= (size_t)n;) {
        unsigned int kind = buf[at], size = get16(buf + at + 1);
        at += 3;
        if (at + size > (size_t)n) return;
        uint8_t *p = buf + at;
        if (bridge < 0 && buf[0] == 2 && msg == 32 && kind == 2 && size == 4)
            printf("QMI %s seq=%d result=%u error=%u\n", s->name, buf[1], get16(p), get16(p+2));
        if (buf[0] == 4 && (msg == 33 || msg == 34) && kind == 2 &&
            size >= 2 && get16(p) == size - 2)
            indication(s, (struct span){ p + 2, size - 2 });
        at += size;
    }
}

static int start_sensor(struct sensor *sensor, struct pollfd *p)
{
    if (sensor->fd >= 0) close(sensor->fd);
    sensor->id = (struct uid){0};
    sensor->requested = now_ms();
    sensor->fd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    *p = (struct pollfd){ sensor->fd, POLLIN, 0 };
    if (sensor->fd < 0 || request(sensor, true)) {
        perror("SSC discovery");
        return -1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    static const char *const names[] = {"accel", "gyro", "mag", "ambient_light_v"};
    struct sensor sensors[12] = {0};
    struct pollfd fds[12];
    bool run = argc == 2 && !strcmp(argv[1], "--bridge");
    int n = run ? 4 : argc - 1;
    if (n < 1 || n > 12) return 2;
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (run) {
        bridge = open("/dev/qcom-ssc", O_RDWR | O_CLOEXEC | O_NOFOLLOW);
        if (bridge < 0) { perror("open SSC"); return 1; }
    }
    int64_t start = now_ms();
    while (lookup_ssc()) {
        if (!run || now_ms() - start > 12000) { puts("SSC unavailable"); return 1; }
        usleep(500000);
    }
    printf("SSC at %u %u\n", endpoint.sq_node, endpoint.sq_port);
    for (int i = 0; i < n; i++) {
        sensors[i].name = run ? names[i] : argv[i + 1];
        sensors[i].kind = i;
        sensors[i].fd = -1;
        if (start_sensor(&sensors[i], &fds[i])) return 1;
    }
    start = now_ms();
    int64_t retry = start + 500;
    while (!fatal && (run || now_ms() < start + 3500)) {
        if (poll(fds, n, 250) < 0) {
            if (errno == EINTR) continue;
            return 1;
        }
        for (int i = 0; i < n; i++) {
            if (fds[i].revents & (POLLHUP | POLLERR | POLLNVAL)) return 1;
            if (fds[i].revents & POLLIN) receive(&sensors[i]);
        }
        if (run && now_ms() >= retry) {
            int64_t now = now_ms();
            uint32_t mask;
            retry = now + 300;
            if (read(bridge, &mask, sizeof(mask)) != sizeof(mask)) {
                perror("read SSC subscriptions");
                return 1;
            }
            for (int i = 0; i < n; i++) {
                struct sensor *s = &sensors[i];
                bool active = (mask & (1U << i)) != 0;
                if (!i && !s->count && now - start > 18000) {
                    fputs("SSC acceleration unavailable\n", stderr);
                    return 1;
                }
                // Discover once. Then let IIO decide which QRTR streams to keep.
                if (!active && (s->count || now - start > 20000)) {
                    if (s->fd >= 0) close(s->fd);
                    fds[i].fd = s->fd = -1;
                    continue;
                }
                int timeout = s->last >= s->requested ? 5000 : 1800;
                if (s->fd >= 0 && (now - s->requested < timeout ||
                                   now - s->last < timeout)) continue;
                if (lookup_ssc() || start_sensor(s, &fds[i])) return 1;
            }
        }
    }
    for (int i = 0; i < n; i++) {
        printf("end %s samples=%u\n", sensors[i].name, sensors[i].count);
        close(sensors[i].fd);
    }
    return fatal ? 1 : 0;
}
