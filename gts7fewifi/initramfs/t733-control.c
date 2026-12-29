// SPDX-License-Identifier: GPL-2.0-only
// Development console for SM-T733. Keep file descriptors across switch_root.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <linux/genetlink.h>
#include <linux/input.h>
#include <linux/loop.h>
#include <linux/magic.h>
#include <linux/netlink.h>
#include <linux/nl80211.h>
#include <linux/openat2.h>
#include <linux/reboot.h>
#include <net/if.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/klog.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

static int dev, proc, sys, kmsg, probe;
static pid_t return_timer = -1;

static void note(const char *text)
{
    dprintf(kmsg, "<6>t733-acm: %s\n", text);
}

static int put_attr(const char *name, const char *val)
{
    int fd = open(name, O_WRONLY);
    if (fd < 0) return -1;
    ssize_t n = write(fd, val, strlen(val));
    close(fd);
    return n == (ssize_t)strlen(val) ? 0 : -1;
}

static int gadget(void)
{
    if (mount("configfs", "/sys/kernel/config", "configfs", 0, NULL) && errno != EBUSY)
        return -1;
    if (chdir("/sys/kernel/config/usb_gadget")) return -1;
    mkdir("t733", 0755);
    if (chdir("t733")) return -1;
    mkdir("strings/0x409", 0755);
    if (put_attr("idVendor", "0x1209") || put_attr("idProduct", "0x0001") ||
        put_attr("strings/0x409/serialnumber", "T733FYDE001") ||
        put_attr("strings/0x409/manufacturer", "Samsung") ||
        put_attr("strings/0x409/product", "SM-T733 FydeOS development")) return -1;
    mkdir("functions/acm.usb0", 0755);
    mkdir("configs/c.1", 0755);
    if (symlink("functions/acm.usb0", "configs/c.1/acm.usb0") && errno != EEXIST)
        return -1;
    note("waiting for UDC");
    // Parent can move the mounts now that our descriptors and cwd are stable.
    dprintf(STDOUT_FILENO, "1");
    close(STDOUT_FILENO);
    for (;;) {
        DIR *dir = fdopendir(openat(sys, "class/udc", O_DIRECTORY | O_RDONLY));
        if (dir) {
            struct dirent *e;
            while ((e = readdir(dir))) {
                if (e->d_name[0] != '.' && !put_attr("UDC", e->d_name)) {
                    note(e->d_name);
                    closedir(dir);
                    return 0;
                }
            }
            closedir(dir);
        }
        usleep(250000);
    }
}

/* loop0 keeps its backing file open for writing even after STATE is gone.
 * A plain sync leaves the outer journal marked for replay. Freeze only the
 * verified backing filesystem after shutdown, immediately before reset. */
static int freeze_host(void)
{
    struct stat block, dir, image, root;
    struct statfs fs;
    struct loop_info64 info;
    int host = open("/mnt/host", O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    int loop = openat(dev, "loop0", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    int os = openat(proc, "1/root", O_RDONLY | O_DIRECTORY | O_CLOEXEC);

    // All descriptors belong to the short-lived shutdown child.
    if (host < 0 || loop < 0 || os < 0 ||
        fstatat(dev, "sda34", &block, 0) || !S_ISBLK(block.st_mode) ||
        fstat(host, &dir) || dir.st_dev != block.st_rdev ||
        fstatfs(host, &fs) || fs.f_type != EXT4_SUPER_MAGIC ||
        fstatat(host, "fydeos/fydeos.img", &image, AT_SYMLINK_NOFOLLOW) ||
        !S_ISREG(image.st_mode) || image.st_dev != dir.st_dev ||
        ioctl(loop, LOOP_GET_STATUS64, &info) || info.lo_device != image.st_dev ||
        info.lo_inode != image.st_ino) {
        note("cannot verify ext4 loop backing store");
        return 1;
    }
    if (fstatat(dev, "loop0p3", &block, 0) || !S_ISBLK(block.st_mode) ||
        fstat(os, &root) || root.st_dev != block.st_rdev ||
        fstatfs(os, &fs) || !(fs.f_flags & ST_RDONLY) ||
        faccessat(sys, "fs/ext4/loop0p3", F_OK, 0) ||
        !faccessat(sys, "fs/ext4/loop0p1", F_OK, 0) || errno != ENOENT ||
        !faccessat(sys, "fs/ext4/dm-0", F_OK, 0) || errno != ENOENT) {
        note("inner filesystems still active or root not read-only");
        return 1;
    }
    if (ioctl(host, FIFREEZE, 0)) {
        dprintf(kmsg, "<4>t733-acm: freeze failed: %m\n");
        return 1;
    }
    note("ext4 host journal frozen");
    return 0;
}

/* The control process keeps its initramfs root across switch_root. Enter
 * PID 1's root only in the bounded child running a system shutdown step. */
static int settle(const char *program, int seconds, int freeze)
{
    pid_t child = fork();
    if (child == 0) {
        if (!program) {
            sync();
            sync();
            _exit(freeze ? freeze_host() : 0);
        }
        int root = openat(proc, "1/root", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (root < 0 || fchdir(root) || chroot(".") || chdir("/"))
            _exit(126);
        if (access(program, X_OK)) _exit(127);
        if (kmsg >= 0) {
            dup2(kmsg, STDOUT_FILENO);
            dup2(kmsg, STDERR_FILENO);
        }
        setenv("PATH", "/usr/sbin:/usr/bin:/sbin:/bin", 1);
        if (!strcmp(program, "/sbin/initctl"))
            execl(program, "initctl", "start", "pre-shutdown",
                  "SHUTDOWN_REASON=t733-serial", NULL);
        else
            execl(program, "chromeos_shutdown", NULL);
        _exit(127);
    }
    if (child > 0) {
        // Also reap a helper that exits during the final polling interval.
        for (int i = 0; i <= seconds * 10; ++i) {
            int status;
            if (i) usleep(100000);
            if (waitpid(child, &status, WNOHANG) == child) {
                dprintf(kmsg, "<6>t733-acm: %s status=%d\n",
                        program ?: "sync", status);
                return status == 0;
            }
        }
        dprintf(kmsg, "<4>t733-acm: %s timed out\n", program ?: "sync");
        kill(child, SIGKILL);
    }
    return 0;
}

static void restart(const char *reason)
{
    int orderly = 0;
    if (return_timer > 0) kill(return_timer, SIGTERM);
    note(*reason ? "returning to recovery" : "restarting");
    if (!faccessat(proc, "1/root/sbin/chromeos_shutdown", X_OK, 0)) {
        // Stop writers before the UFS driver offlines the disk. Keep the
        // reboot syscall here so that the recovery target is preserved.
        // shill alone has a 10 s stop timeout. Two 5 s ath11k TX flush
        // waits can consume that before other pre-shutdown jobs finish.
        // Keep a finite limit for a wedged service or disconnected host.
        orderly = settle("/sbin/initctl", 20, 0);
        orderly &= settle("/sbin/chromeos_shutdown", 12, 0);
    }
    int synced = settle(NULL, 6, orderly);
    syscall(SYS_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2,
            LINUX_REBOOT_CMD_RESTART2, reason);
    dprintf(kmsg, "<3>t733-acm: restart failed: %m\n");
    if (orderly && synced) {
        int host = open("/mnt/host", O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
        if (host < 0 || ioctl(host, FITHAW, 0))
            dprintf(kmsg, "<3>t733-acm: thaw failed: %m\n");
        if (host >= 0) close(host);
    }
}

static void send_data(int fd, const char *data, int n)
{
    for (int i = 0; i < n;) {
        struct pollfd p = {fd, POLLOUT | POLLIN, 0};
        if (poll(&p, 1, 500) <= 0 || (p.revents & POLLIN)) break;
        ssize_t len = write(fd, data + i, n - i);
        if (len <= 0) break;
        i += len;
    }
    struct pollfd out = {fd, POLLOUT, 0};
    if (poll(&out, 1, 500) > 0) dprintf(fd, "\nT733 END\n");
}

static void send_log(int fd)
{
    static char log[256 * 1024];
    int n = klogctl(3, log, sizeof(log));
    send_data(fd, log, n);
}

/* Only the temporary probe image offers userspace log access. Its old
 * initramfs root is deliberately kept separate from PID 1's new root. */
static void boot_logs(int fd)
{
    static char buf[256 * 1024];
    static const char *const paths[] = {
#ifdef T733_PERIPHERALS
        "run/t733-peripherals.log"
#else
        "etc/lsb-release", "run/t733-arc-graphics.log", "run/tmpfiles.log", "var/log/boot.log",
#ifdef T733_AUDIO_PROBE
        "run/t733-audio.log",
#endif
        "var/log/upstart/udev-trigger-early.log", "var/log/upstart/ui.log",
        "var/log/upstart/arc-system-mount.log", "var/log/upstart/arc-prepare-host-generated-dir.log",
        "var/log/upstart/t733-usb-idle.log", "var/log/power_manager/powerd.LATEST",
        "var/log/ui/ui.LATEST", "var/log/chrome/chrome", "var/log/messages"
#endif
    };
    size_t n = 0;
    int root = openat(proc, "1/root", O_PATH | O_DIRECTORY);
    if (root >= 0) {
        const struct open_how how = {
            .flags = O_RDONLY | O_NONBLOCK | O_CLOEXEC,
            .resolve = RESOLVE_IN_ROOT | RESOLVE_NO_MAGICLINKS
        };
        for (size_t i = 0; i < sizeof(paths) / sizeof(*paths); i++) {
            int f = syscall(SYS_openat2, root, paths[i], &how, sizeof(how));
            if (f < 0) continue;
            struct stat st;
            if (!fstat(f, &st) && S_ISREG(st.st_mode)) {
                int len = snprintf(buf+n, sizeof(buf)-n, "\n--- %s ---\n", paths[i]);
                if (len < 0 || (size_t)len >= sizeof(buf)-n) {
                    close(f);
                    break;
                }
                n += len;
#ifdef T733_PERIPHERALS
                size_t max = 196608;
#else
                size_t max = i == 1 ? 24576 : i < 10 ? 7168 : 65536;
#endif
                if (max > sizeof(buf)-n) max = sizeof(buf)-n;
                if (st.st_size > (off_t)max) lseek(f, -(off_t)max, SEEK_END);
                ssize_t got = read(f, buf+n, max);
                if (got > 0) n += got;
            }
            close(f);
        }
        close(root);
    }
    send_data(fd, buf, n);
}

static void display(int fd)
{
    static char data[32768];
    int n = 0;
    const char *paths[] = {"class/drm/card0-DSI-1/status", "class/drm/card0-DSI-1/modes",
                           "class/drm/card1-DSI-1/status", "class/drm/card1-DSI-1/modes",
                           "class/graphics/fb0/name", "class/graphics/fb0/virtual_size",
                           "kernel/debug/dri/0/clients", "kernel/debug/dri/1/clients",
                           "kernel/debug/dri/0/state", "kernel/debug/dri/1/state"};
    for (size_t i = 0; i < sizeof(paths) / sizeof(*paths); ++i) {
        if ((size_t)n + 256 >= sizeof(data)) break;
        int f = openat(sys, paths[i], O_RDONLY | O_NONBLOCK);
        if (f < 0) continue;
        n += snprintf(data + n, sizeof(data) - n, "\n%s\n", paths[i]);
        ssize_t got;
        while ((got = read(f, data + n, sizeof(data) - n)) > 0) n += got;
        close(f);
    }
    send_data(fd, data, n);
}

static void report(int fd, int details)
{
    DIR *d = fdopendir(openat(proc, ".", O_DIRECTORY | O_RDONLY));
    struct dirent *e;
    int chrome = 0, session = 0, dbus = 0, udev = 0, shill = 0, tpm = 0;
    int conntrackd = 0;
    static char tasks[65536];
    size_t used = 0;
    if (d) {
        while ((e = readdir(d))) {
            if (*e->d_name < '1' || *e->d_name > '9') continue;
            char path[48], name[64] = {0};
            snprintf(path, sizeof(path), "%.12s/comm", e->d_name);
            int f = openat(proc, path, O_RDONLY);
            if (f < 0) continue;
            ssize_t n = read(f, name, sizeof(name)-1);
            close(f);
            if (n <= 0) continue;
            chrome += !strcmp(name, "chrome\n");
            session += !strcmp(name, "session_manager\n");
            dbus += !strcmp(name, "dbus-daemon\n");
            udev += !strcmp(name, "udevd\n") || !strcmp(name, "systemd-udevd\n");
            shill += !strcmp(name, "shill\n");
            tpm += !strcmp(name, "tpm2-simulator\n");
            // Report only this system worker, without the connection table
            // or a task list. Flag multiple workers as ambiguous.
            if (!strcmp(name, "conntrackd\n"))
                conntrackd = conntrackd ? -1 : atoi(e->d_name);
            if (details && used + 96 < sizeof(tasks))
                used += snprintf(tasks+used, sizeof(tasks)-used, "%.12s %s", e->d_name, name);
        }
        closedir(d);
    }
    if (details) {
        send_data(fd, tasks, used);
        return;
    }
    dprintf(fd, "T733 REPORT udev=%d dbus=%d session=%d chrome=%d wifi=%d card=%d shill=%d tpm=%d"
            " conntrackd_pid=%d\n",
            udev, dbus, session, chrome, !faccessat(sys, "class/net/wlan0", F_OK, 0),
            !faccessat(dev, "dri/card0", F_OK, 0) || !faccessat(dev, "dri/card1", F_OK, 0),
            shill, tpm, conntrackd);
}

/* Read only the cover switch state. Never read or forward input records. */
static void cover_status(int fd)
{
    int pogo = -1, pen = -1, lid = -1, tablet = -1;
    for (int i = 0; i < 32; ++i) {
        char path[40], name[80] = {0};
        snprintf(path, sizeof(path), "class/input/event%d/device/name", i);
        int f = openat(sys, path, O_RDONLY | O_CLOEXEC);
        if (f < 0) continue;
        ssize_t n = read(f, name, sizeof(name) - 1);
        close(f);
        if (n <= 0) continue;
        int keyboard = !strcmp(name, "Samsung Book Cover Switches\n");
        int digitizer = !strcmp(name, "Wacom W9021 Digitizer\n");
        if (!keyboard && !digitizer && strcmp(name, "SM-T733 Lid Switch\n")) continue;
        snprintf(path, sizeof(path), "input/event%d", i);
        f = openat(dev, path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (f < 0) continue;
        unsigned long switches = 0;
        if (ioctl(f, EVIOCGSW(sizeof(switches)), &switches) >= 0) {
            if (keyboard) {
                tablet = !!(switches & (1UL << SW_TABLET_MODE));
                pogo = !!(switches & (1UL << SW_MACHINE_COVER));
            } else if (digitizer) {
                pen = !!(switches & (1UL << SW_MACHINE_COVER));
            } else {
                lid = !!(switches & (1UL << SW_LID));
            }
        }
        close(f);
    }
    dprintf(fd, "cover lid_closed=%d tablet_mode=%d wacom=%d pogo=%d powerd_lid=%d\n",
            pen > 0 || pogo > 0, tablet, pen, pogo, lid);
    int f = openat(proc, "interrupts", O_RDONLY | O_CLOEXEC);
    if (f < 0) return;
    FILE *input = fdopen(f, "r");
    if (!input) { close(f); return; }
    char line[512];
    while (fgets(line, sizeof(line), input)) {
        char *tag = strstr(line, "pogo-"), *p = strchr(line, ':');
        if (!tag || !p) continue;
        unsigned long total = 0;
        ++p;
        for (int i = 0; i < 8; ++i) {
            char *end = NULL;
            total += strtoul(p, &end, 10);
            if (end == p) break;
            p = end;
        }
        tag[strcspn(tag, " \t\n")] = 0;
        dprintf(fd, "cover %s_irqs=%lu\n", tag, total);
    }
    fclose(input);
}

static void sensor_status(int fd)
{
    DIR *bus = fdopendir(openat(sys, "bus/iio/devices", O_DIRECTORY | O_RDONLY | O_CLOEXEC));
    if (!bus) return;
    struct dirent *entry;
    while ((entry = readdir(bus))) {
        if (strncmp(entry->d_name, "iio:device", 10)) continue;
        int dir = openat(dirfd(bus), entry->d_name, O_DIRECTORY | O_RDONLY | O_CLOEXEC);
        if (dir < 0) continue;
        const char *attrs[] = {"name", "sampling_frequency", "buffer/enable", "buffered_samples"};
        char fields[4][48] = {0};
        for (int i = 0; i < 4; ++i) {
            int f = openat(dir, attrs[i], O_RDONLY | O_CLOEXEC);
            if (f < 0) continue;
            if (read(f, fields[i], sizeof(fields[i]) - 1) > 0)
                fields[i][strcspn(fields[i], "\n")] = 0;
            close(f);
        }
        dprintf(fd, "sensor %s %s hz=%s enabled=%s samples=%s\n",
                entry->d_name, fields[0], fields[1], fields[2], fields[3]);
        if (!strcmp(fields[0], "als") && !strcmp(fields[2], "1")) {
            int f = openat(dir, "in_illuminance_raw", O_RDONLY | O_CLOEXEC);
            if (f >= 0) {
                char lux[32] = {0};
                if (read(f, lux, sizeof(lux) - 1) > 0) {
                    lux[strcspn(lux, "\n")] = 0;
                    dprintf(fd, "ambient lux=%s\n", lux);
                }
                close(f);
            }
        }
        close(dir);
    }
    closedir(bus);
}

static void hardware(int fd)
{
    cover_status(fd);
    sensor_status(fd);
    const char *classes[] = {"input", "drm", "power_supply", "net", "backlight", "bluetooth", "sound", "video4linux"};
    for (unsigned i = 0; i < sizeof(classes)/sizeof(*classes); i++) {
        char group[64];
        snprintf(group, sizeof(group), "class/%s", classes[i]);
        DIR *d = fdopendir(openat(sys, group, O_DIRECTORY | O_RDONLY));
        if (!d) continue;
        struct dirent *e;
        while ((e = readdir(d))) {
            if (e->d_name[0] == '.' || (!i && strncmp(e->d_name, "input", 5))) continue;
            char path[128], value[80] = {0};
            snprintf(path, sizeof(path), "%.64s/%s", e->d_name,
                     (!i || i == 7) ? "name" : i == 1 ? "enabled" : i == 4 ? "actual_brightness" : "type");
            int f = openat(dirfd(d), path, O_RDONLY);
            if (f >= 0) {
                ssize_t n = read(f, value, sizeof(value)-1);
                if (n > 0) value[strcspn(value, "\n")] = 0;
                close(f);
            }
            dprintf(fd, "%s %s %s\n", classes[i], e->d_name, value);
            /* Runtime PM only. Never open a video or sensor device here. */
            if (i == 7 && (!strncmp(value, "imx355 ", 7) || !strncmp(value, "gc5035 ", 7) ||
                           !strncmp(value, "dw9808 ", 7))) {
                snprintf(path, sizeof(path), "%.64s/device/power/runtime_status", e->d_name);
                f = openat(dirfd(d), path, O_RDONLY | O_CLOEXEC);
                if (f >= 0) {
                    char state[24] = {0};
                    if (read(f, state, sizeof(state)-1) > 0) {
                        state[strcspn(state, "\n")] = 0;
                        dprintf(fd, "camera %.6s power=%s\n", value, state);
                    }
                    close(f);
                }
            }
        }
        closedir(d);
    }
    dprintf(fd, "T733 END\n");
}

/* Query only the kernel's existing nl80211 cache. Do not request a new scan,
 * invoke programs from the installed OS or return network identifiers. */
static int scan_query(int sock, int family, unsigned ifindex)
{
    const int lookup = family == GENL_ID_CTRL;
    struct {
        struct nlmsghdr header;
        struct genlmsghdr genl;
        struct nlattr attr;
        union {
            char name[GENL_NAMSIZ];
            unsigned index;
        } value;
    } req = {
        .header = {
            .nlmsg_type = family,
            .nlmsg_flags = NLM_F_REQUEST | (lookup ? 0 : NLM_F_DUMP),
            .nlmsg_seq = lookup ? 1 : 2,
        },
        .genl = {
            .cmd = lookup ? CTRL_CMD_GETFAMILY : NL80211_CMD_GET_SCAN,
            .version = 1,
        },
        .attr = {
            .nla_type = lookup ? CTRL_ATTR_FAMILY_NAME : NL80211_ATTR_IFINDEX,
            .nla_len = NLA_HDRLEN + (lookup ? sizeof(NL80211_GENL_NAME) : sizeof(ifindex)),
        },
    };
    if (lookup)
        memcpy(req.value.name, NL80211_GENL_NAME, sizeof(NL80211_GENL_NAME));
    else
        req.value.index = ifindex;
    req.header.nlmsg_len = NLMSG_LENGTH(GENL_HDRLEN + NLA_ALIGN(req.attr.nla_len));
    struct sockaddr_nl dest = {.nl_family = AF_NETLINK};
    if (sendto(sock, &req, req.header.nlmsg_len, 0, (struct sockaddr *)&dest, sizeof(dest)) < 0)
        return -errno;

    int count = 0;
    /* Bound the entire exchange even for an overflowing or interrupted dump. */
    struct timespec start, now;
    clock_gettime(CLOCK_MONOTONIC, &start);
    for (int i = 0; i < 128; i++) {
        clock_gettime(CLOCK_MONOTONIC, &now);
        long ms = (now.tv_sec - start.tv_sec) * 1000 + (now.tv_nsec - start.tv_nsec) / 1000000;
        struct pollfd p = {sock, POLLIN, 0};
        if (ms >= 300 || poll(&p, 1, 300 - ms) <= 0) return -ETIMEDOUT;
        union { struct nlmsghdr header; char buf[32768]; } reply;
        int left = recv(sock, reply.buf, sizeof(reply.buf), MSG_TRUNC);
        if (left < 0) return -errno;
        if ((size_t)left > sizeof(reply.buf)) return -EMSGSIZE;
        for (struct nlmsghdr *h = &reply.header; NLMSG_OK(h, left); h = NLMSG_NEXT(h, left)) {
            if (h->nlmsg_seq != req.header.nlmsg_seq) continue;
            if (h->nlmsg_flags & NLM_F_DUMP_INTR) return -EINTR;
            if (h->nlmsg_type == NLMSG_ERROR || h->nlmsg_type == NLMSG_DONE) {
                int status = 0;
                if (h->nlmsg_len >= NLMSG_LENGTH(sizeof(status)))
                    memcpy(&status, NLMSG_DATA(h), sizeof(status));
                if (status) return status;
                return !lookup && h->nlmsg_type == NLMSG_DONE ? count : -EPROTO;
            }
            if (h->nlmsg_type != family || h->nlmsg_len < NLMSG_LENGTH(GENL_HDRLEN))
                continue;
            int remaining = NLMSG_PAYLOAD(h, GENL_HDRLEN);
            char *data = (char *)NLMSG_DATA(h) + GENL_HDRLEN;
            while (remaining >= NLA_HDRLEN) {
                struct nlattr *a = (struct nlattr *)data;
                if (a->nla_len < NLA_HDRLEN || a->nla_len > remaining) return -EPROTO;
                int type = a->nla_type & NLA_TYPE_MASK;
                if (lookup && type == CTRL_ATTR_FAMILY_ID && a->nla_len == NLA_HDRLEN + 2) {
                    unsigned short id;
                    memcpy(&id, data + NLA_HDRLEN, sizeof(id));
                    return id;
                }
                if (!lookup && type == NL80211_ATTR_BSS) {
                    count++;
                    break;
                }
                remaining -= NLA_ALIGN(a->nla_len);
                data += NLA_ALIGN(a->nla_len);
            }
        }
    }
    return -EOVERFLOW;
}

static void wifi_count(int fd)
{
    unsigned index = if_nametoindex("wlan0");
    int count = -ENODEV;
    if (index) {
        int sock = socket(AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC, NETLINK_GENERIC);
        if (sock < 0) {
            count = -errno;
        } else {
            int id = scan_query(sock, GENL_ID_CTRL, 0);
            count = id < 0 ? id : scan_query(sock, id, index);
            close(sock);
        }
    }
    dprintf(fd, "wifi_cached_bss=%d\n", count);
}

static void binder_nodes(int fd, int base, const char *prefix)
{
    const char *const paths[] = {"binder", "hwbinder", "vndbinder"};
    for (size_t i = 0; i < sizeof(paths) / sizeof(*paths); ++i) {
        char path[128];
        struct stat st;
        snprintf(path, sizeof(path), "%s%s", prefix, paths[i]);
        if (fstatat(base, path, &st, AT_SYMLINK_NOFOLLOW)) continue;
        dprintf(fd, "%s mode=%o dev=%u:%u\n", path, st.st_mode,
                major(st.st_rdev), minor(st.st_rdev));
        if (S_ISLNK(st.st_mode)) {
            const struct open_how how = {
                .flags = O_PATH | O_CLOEXEC,
                .resolve = RESOLVE_IN_ROOT | RESOLVE_NO_MAGICLINKS
            };
            int node = syscall(SYS_openat2, base, path, &how, sizeof(how));
            if (node >= 0 && !fstat(node, &st))
                dprintf(fd, "%s target=%u:%u\n", path, major(st.st_rdev), minor(st.st_rdev));
            else
                dprintf(fd, "%s unresolved errno=%d\n", path, errno);
            if (node >= 0) close(node);
        }
    }
}

static void binder_status(int fd)
{
    binder_nodes(fd, dev, "binderfs/");
    DIR *d = fdopendir(openat(proc, ".", O_DIRECTORY | O_RDONLY));
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (*e->d_name < '1' || *e->d_name > '9' || !strcmp(e->d_name, "1")) continue;
        char path[64], comm[32] = {0};
        snprintf(path, sizeof(path), "%.12s/comm", e->d_name);
        int f = openat(proc, path, O_RDONLY);
        if (f < 0) continue;
        ssize_t n = read(f, comm, sizeof(comm)-1);
        close(f);
        if (n != 5 || strcmp(comm, "init\n")) continue;
        snprintf(path, sizeof(path), "%.12s/root", e->d_name);
        int root = openat(proc, path, O_DIRECTORY | O_PATH);
        if (root < 0) continue;
        if (!faccessat(root, "system/bin/init", F_OK, 0)) {
            dprintf(fd, "arc_init=%.12s\n", e->d_name);
            binder_nodes(fd, root, "dev/");
            close(root);
            break;
        }
        close(root);
    }
    closedir(d);
}

/* Fixed paths only. Do not expose network names, input events or account
 * data when testing whether the userspace drivers have started. */
static void health(int fd)
{
    const struct { int dir; const char *path; } files[] = {
        {proc, "uptime"}, {proc, "asound/cards"}, {proc, "asound/pcm"},
        {proc, "cgroups"}, {proc, "net/ip_tables_names"}, {proc, "net/ip6_tables_names"},
        {sys, "class/udc/a600000.usb/state"}, {sys, "kernel/config/usb_gadget/t733/UDC"},
        {sys, "class/net/wlan0/operstate"}, {sys, "class/net/wlan0/flags"},
        {sys, "class/net/wlan0/carrier"}, {sys, "class/net/wlan0/statistics/rx_packets"},
        {sys, "class/net/wlan0/statistics/tx_packets"},
        {sys, "class/rfkill/rfkill0/type"}, {sys, "class/rfkill/rfkill0/state"},
        {sys, "class/rfkill/rfkill1/type"}, {sys, "class/rfkill/rfkill1/state"},
        {sys, "class/power_supply/battery/capacity"}, {sys, "class/power_supply/battery/status"},
        {sys, "class/power_supply/sm5714-battery/capacity"},
        {sys, "class/power_supply/sm5714-charger/status"},
        {sys, "kernel/mm/lru_gen/enabled"}, {sys, "kernel/debug/devices_deferred"},
        {sys, "kernel/debug/asoc/components"}, {sys, "kernel/debug/asoc/dais"},
        {sys, "class/thermal/thermal_zone0/temp"}, {sys, "class/thermal/thermal_zone0/type"},
        {sys, "class/thermal/thermal_zone1/temp"}, {sys, "class/thermal/thermal_zone1/type"},
    };
    char buf[2048];
    for (size_t i = 0; i < sizeof(files) / sizeof(*files); ++i) {
        int f = openat(files[i].dir, files[i].path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (f < 0) continue;
        ssize_t n = read(f, buf, sizeof(buf) - 1);
        close(f);
        if (n <= 0) continue;
        buf[n] = 0;
        dprintf(fd, "%s %s%s", files[i].path, buf, buf[n - 1] == '\n' ? "" : "\n");
    }
    dprintf(fd, "binder=%d hwbinder=%d vndbinder=%d tracefs=%d media_cpuset=%d\n",
            !faccessat(dev, "binderfs/binder", F_OK, 0), !faccessat(dev, "binderfs/hwbinder", F_OK, 0),
            !faccessat(dev, "binderfs/vndbinder", F_OK, 0), !faccessat(sys, "kernel/tracing/trace", F_OK, 0),
            !faccessat(sys, "fs/cgroup/cpuset/user_space/media/tasks", F_OK, 0));
    binder_status(fd);
    wifi_count(fd);
    dprintf(fd, "T733 END\n");
}

static void command(int fd, const char *line)
{
    if (!strcmp(line, "T733 STATUS")) {
        char init[128] = {0};
        int f = openat(proc, "1/comm", O_RDONLY);
        if (f >= 0) {
            ssize_t n = read(f, init, sizeof(init)-1);
            if (n > 0) init[strcspn(init, "\n")] = 0;
            close(f);
        }
        dprintf(fd, "T733 LINUX init=%s ufs=%d root=%d drm=%d input=%d\n", init,
                !faccessat(dev, "sda34", F_OK, 0), !faccessat(dev, "loop0p3", F_OK, 0),
                !faccessat(dev, "dri/renderD128", F_OK, 0), !faccessat(dev, "input/event0", F_OK, 0));
    } else if (!strcmp(line, "T733 REPORT")) {
        report(fd, 0);
    } else if (probe && !strcmp(line, "T733 TASKS")) {
        report(fd, 1);
    } else if (probe && !strcmp(line, "T733 BOOTLOG")) {
        boot_logs(fd);
    } else if (probe && !strcmp(line, "T733 HEALTH")) {
        health(fd);
    } else if (!strcmp(line, "T733 HARDWARE")) {
        hardware(fd);
    } else if (!strcmp(line, "T733 DISPLAY")) {
        display(fd);
    } else if (!strcmp(line, "T733 LOG")) {
        send_log(fd);
    } else if (!strcmp(line, "T733 BOOT TWRP") || !strcmp(line, "T733 BOOT REBOOT")) {
        dprintf(fd, "T733 OK %s\n", line + 10);
        usleep(200000);
        restart(!strcmp(line + 10, "TWRP") ? "recovery" : "");
    } else {
        dprintf(fd, "T733 REJECT\n");
    }
}

int main(int argc, char **argv)
{
    probe = argc == 2 && !strcmp(argv[1], "probe");
    signal(SIGHUP, SIG_IGN);
    signal(SIGPIPE, SIG_IGN);
    put_attr("/proc/self/oom_score_adj", "-1000");
    kmsg = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    dev = open("/dev", O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    proc = open("/proc", O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    sys = open("/sys", O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    if (probe) {
        return_timer = fork();
        if (!return_timer) {
            close(STDOUT_FILENO);
            sleep(180);
            restart("recovery");
            _exit(1);
        }
    }
    if (dev < 0 || proc < 0 || sys < 0 || gadget()) {
        dprintf(kmsg, "<3>t733-acm: configfs failed: %m\n");
        return 1;
    }
    for (;;) {
        int fd = openat(dev, "ttyGS0", O_RDWR | O_NONBLOCK | O_NOCTTY | O_CLOEXEC);
        if (fd >= 0) {
            struct termios t;
            if (!tcgetattr(fd, &t)) {
                cfmakeraw(&t);
                tcsetattr(fd, TCSANOW, &t);
            }
            char line[96];
            size_t n = 0;
            struct pollfd p = {fd, POLLIN, 0};
            while (poll(&p, 1, -1) > 0) {
                char c;
                if (read(fd, &c, 1) != 1) break;
                if (c == '\n') {
                    if (n < sizeof(line)) {
                        line[n] = 0;
                        command(fd, line);
                    }
                    n = 0;
                } else if (n < sizeof(line) && c >= 32 && c <= 126) {
                    line[n++] = c;
                } else {
                    n = sizeof(line);
                }
            }
            close(fd);
        }
        usleep(100000);
    }
}
