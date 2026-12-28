// SPDX-License-Identifier: GPL-2.0-only
/* Wait for the local, version 1 TQFTP QRTR server before booting MPSS. */
#include <endian.h>
#include <linux/qrtr.h>
#include <poll.h>
#include <stdio.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define TQFTP_SERVICE 4096
#define TQFTP_VERSION 1

static long elapsed_ms(const struct timespec *start)
{
    struct timespec now;

    clock_gettime(CLOCK_MONOTONIC, &now);
    return (now.tv_sec - start->tv_sec) * 1000 +
           (now.tv_nsec - start->tv_nsec) / 1000000;
}

int main(void)
{
    struct sockaddr_qrtr local = { .sq_family = AF_QIPCRTR }, from;
    struct qrtr_ctrl_pkt pkt = { .cmd = htole32(QRTR_TYPE_NEW_LOOKUP) };
    struct timespec start;
    socklen_t len = sizeof(local);
    int fd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    struct pollfd p = { .fd = fd, .events = POLLIN };
    long remaining;

    if (fd < 0 || getsockname(fd, (void *)&local, &len) ||
        clock_gettime(CLOCK_MONOTONIC, &start)) {
        perror("TQFTP lookup setup");
        return 1;
    }
    local.sq_port = QRTR_PORT_CTRL;
    pkt.server.service = htole32(TQFTP_SERVICE);
    if (sendto(fd, &pkt, sizeof(pkt), 0, (void *)&local, len) != sizeof(pkt)) {
        perror("TQFTP lookup send");
        return 1;
    }
    while ((remaining = 5000 - elapsed_ms(&start)) > 0 &&
           poll(&p, 1, remaining) > 0 && (p.revents & POLLIN)) {
        len = sizeof(from);
        if (recvfrom(fd, &pkt, sizeof(pkt), MSG_TRUNC, (void *)&from, &len) != sizeof(pkt) ||
            len != sizeof(from) || from.sq_family != AF_QIPCRTR ||
            from.sq_node != local.sq_node || from.sq_port != QRTR_PORT_CTRL)
            continue;
        if (le32toh(pkt.cmd) == QRTR_TYPE_NEW_SERVER &&
            le32toh(pkt.server.service) == TQFTP_SERVICE &&
            le32toh(pkt.server.instance) == TQFTP_VERSION &&
            le32toh(pkt.server.node) == local.sq_node && pkt.server.port) {
            close(fd);
            return 0;
        }
    }
    fputs("No local QRTR TQFTP service v1\n", stderr);
    return 1;
}
