// SPDX-License-Identifier: GPL-2.0-only
// Configure the SM-T733's UART controller when WCN6750 NVM has no unique
// address. The public address belongs to this tablet and never goes to kmsg.
#define _GNU_SOURCE
#include <bluetooth/hci.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

/* Linux Bluetooth management API, little-endian wire format. */
enum { READ_CONFIG_INFO = 0x0037, SET_PUBLIC_ADDRESS = 0x0039,
       OPT_PUBLIC_ADDRESS = 2, CMD_COMPLETE = 1, CMD_STATUS = 2 };

static int hex_value(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool parse_address(const char *text, ssize_t len, uint8_t address[6])
{
    if (len != 17 && !(len == 18 && text[17] == '\n')) return false;
    unsigned any = 0, all = 255;
    for (int i = 0; i < 6; ++i) {
        int hi = hex_value(text[i * 3]), lo = hex_value(text[i * 3 + 1]);
        if (hi < 0 || lo < 0 || (i < 5 && text[i * 3 + 2] != ':')) return false;
        address[5 - i] = hi * 16 + lo;
        any |= address[5 - i];
        all &= address[5 - i];
    }
    return any && all != 255;
}

static bool read_address(uint8_t address[6])
{
    int fd = open("/mnt/host/fydeos/bt-address", O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return false;
    char text[19];
    struct stat st;
    bool ok = !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_uid == 0 &&
              !(st.st_mode & 077) && st.st_nlink == 1 &&
              parse_address(text, read(fd, text, sizeof(text)), address);
    close(fd);
    return ok;
}

static int exchange(int fd, unsigned op, const uint8_t *address)
{
    uint8_t cmd[12] = {op, 0, 0, 0, address ? 6 : 0, 0};
    size_t size = address ? 12 : 6;
    if (address) memcpy(cmd + 6, address, 6);
    /* hci_mgmt_cmd returns zero after queueing CMD_STATUS while firmware
     * setup is in progress. Consume that response before the next query. */
    ssize_t sent = send(fd, cmd, size, MSG_NOSIGNAL);
    if (sent < 0) return -errno;
    if (sent && sent != (ssize_t)size) return -EIO;
    for (int i = 0; i < 16; ++i) {
        struct pollfd ready = {fd, POLLIN, 0};
        if (poll(&ready, 1, 500) <= 0) return -ETIMEDOUT;
        uint8_t event[128];
        ssize_t n = recv(fd, event, sizeof(event), MSG_TRUNC);
        if (n < 9 || n > (ssize_t)sizeof(event) || event[1] || event[2] ||
            event[3] || event[4] != n - 6 || event[5] || event[6] != op || event[7])
            continue;
        if (event[0] == CMD_STATUS)
            return event[8] == 0x11 ? -EAGAIN : -EPROTO; /* invalid index */
        if (event[0] != CMD_COMPLETE || event[8]) return -EPROTO;
        /* The reply ends with le32 missing_options in both cases. */
        if (n != (address ? 13 : 19)) return -EPROTO;
        if (!address && !(event[11] & OPT_PUBLIC_ADDRESS)) return -ENOTSUP;
        if (event[n - 3] || event[n - 2] || event[n - 1]) return -ENOTSUP;
        return event[n - 4];
    }
    return -ETIMEDOUT;
}

/* A successful SET_PUBLIC_ADDRESS queues another firmware setup. Read the
 * resulting kernel address locally before reporting that the setup worked. */
static int verify_controller_address(const uint8_t address[6])
{
    int fd = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);
    if (fd < 0) return -errno;
    int result = -EADDRNOTAVAIL;
    for (int i = 0; i < 60; ++i) {
        struct hci_dev_info info = {.dev_id = 0};
        if (!ioctl(fd, HCIGETDEVINFO, &info) && (info.type & 0xf) == HCI_UART &&
            !memcmp(info.bdaddr.b, address, 6)) {
            result = 0;
            break;
        }
        usleep(100000);
    }
    close(fd);
    return result;
}

static int configure_controller(int log, const uint8_t address[6])
{
    int raw = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);
    if (raw < 0) return -errno;
    struct hci_dev_info info = {.dev_id = 0};
    int rc = ioctl(raw, HCIGETDEVINFO, &info);
    close(raw);
    if (rc < 0 || (info.type & 0xf) != HCI_UART) return -ENODEV;
    struct sockaddr_hci sa = {
        .hci_family = AF_BLUETOOTH, .hci_dev = HCI_DEV_NONE, .hci_channel = HCI_CHANNEL_CONTROL,
    };
    int fd = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK, BTPROTO_HCI);
    if (fd < 0) return -errno;
    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa))) {
        rc = -errno;
        close(fd);
        return rc;
    }
    /* Firmware download and the initial setup must finish before hci0 can
     * appear on the management channel. Never force power or change a
     * previously configured address. */
    for (int i = 0; i < 80; ++i) {
        rc = exchange(fd, READ_CONFIG_INFO, NULL);
        if (rc != -EAGAIN) break;
        usleep(100000);
    }
    dprintf(log, "<6>t733-bt: hci0 missing_options=%d\n", rc);
    if (rc == OPT_PUBLIC_ADDRESS) {
        rc = exchange(fd, SET_PUBLIC_ADDRESS, address);
        dprintf(log, "<6>t733-bt: hci0 after local provisioning missing_options=%d\n", rc);
    }
    close(fd);
    if (!rc) {
        rc = verify_controller_address(address);
        dprintf(log, "<6>t733-bt: hci0 matches local controller address=%d\n", !rc);
    }
    return rc;
}

/* Start after mounting FYDEHOST. Neither module loading nor controller
 * configuration may delay PID 1 or the independent ACM restart service. */
static void t733_start_bluetooth(int log)
{
    uint8_t address[6];
    if (!read_address(address)) return;
    int sys = open("/sys", O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (sys < 0) return;
    if (fork() == 0) {
        alarm(30);
        for (int i = 0; i < 180; ++i) {
            if (!faccessat(sys, "class/bluetooth/hci0", F_OK, 0)) {
                int rc = configure_controller(log, address);
                if (rc) dprintf(log, "<4>t733-bt: controller setup status=%d\n", rc);
                _exit(rc != 0);
            }
            usleep(100000);
        }
        _exit(1);
    }
    close(sys);
}

int main(void)
{
    int log = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    t733_start_bluetooth(log);
    return 0;
}
