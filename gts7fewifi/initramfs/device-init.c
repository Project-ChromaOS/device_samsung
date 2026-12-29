// SPDX-License-Identifier: GPL-3.0-only
// Device setup runs in the initramfs before the host mount is moved.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/reboot.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static int kmsg_fd;
#define log_msg(fmt, ...) dprintf(kmsg_fd, "<6>chroma-init: " fmt "\n", ##__VA_ARGS__)

static void recovery(void)
{
    syscall(SYS_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2,
            LINUX_REBOOT_CMD_RESTART2, "recovery");
}

static int fail(const char *message)
{
    log_msg("%s", message);
    return 1;
}

/* The SM-T733 PMIC counts seconds from a device-specific starting point.
 * The installer saves the unmodified RTC and host UTC at the same instant.
 * Never write the PMIC or replace an already reasonable system clock. */
static void t733_clock(void) {
    long long raw, ref, utc;
    struct timespec now;
    if (clock_gettime(CLOCK_REALTIME, &now) || now.tv_sec >= 1704067200)
        return;
    FILE *f = fopen("/mnt/host/fydeos/clock", "r");
    if (!f) return;
    int n = fscanf(f, "%lld %lld", &ref, &utc);
    fclose(f);
    if (n != 2 || ref < 0 || ref > 4294967295LL || utc < 1704067200 || utc > 4102444800LL)
        return;
    f = fopen("/sys/class/rtc/rtc0/since_epoch", "r");
    if (!f) return;
    n = fscanf(f, "%lld", &raw);
    fclose(f);
    if (n != 1 || raw < ref || raw > ref + 631152000) return;
    now.tv_sec = utc + raw - ref;
    now.tv_nsec = 0;
    if (clock_settime(CLOCK_REALTIME, &now))
        log_msg("SM-T733 clock calibration failed: %s", strerror(errno));
    else
        log_msg("SM-T733 UTC from RTC reference: %lld", (long long)now.tv_sec);
}

#ifdef T733_DEBUG
static int start_console(void)
{
    char args[2048] = {0};
    int fd = open("/proc/cmdline", O_RDONLY);
    if (fd < 0 || read(fd, args, sizeof(args) - 1) <= 0)
        return fail("Cannot read SM-T733 boot mode");
    close(fd);
    int diagnostic = strstr(args, "t733.diagnostic=1") != NULL;
    if (diagnostic || strstr(args, "t733.probe=1")) {
        // Independent fallback if the console or its orderly shutdown
        // path fails. The normal probe return starts at 180 seconds.
        pid_t timer = fork();
        if (timer < 0)
            return fail("Cannot start recovery timer");
        if (!timer) {
            sleep(diagnostic ? 75 : 225);
            if (!diagnostic) {
                if (fork() == 0) {
                    sync();
                    _exit(0);
                }
                sleep(2);
            }
            recovery();
            _exit(1);
        }
    }
    int notify[2];
    if (pipe(notify))
        return fail("Cannot create console handshake");
    pid_t helper = fork();
    if (helper < 0)
        return fail("Cannot start console");
    if (!helper) {
        close(notify[0]);
        if (dup2(notify[1], STDOUT_FILENO) < 0)
            _exit(126);
        close(notify[1]);
        const char *mode = strstr(args, "t733.probe=1") ? "probe" : "normal";
        execl("/t733-control", "t733-control", mode, NULL);
        _exit(127);
    }
    close(notify[1]);
    struct pollfd ready = {notify[0], POLLIN, 0};
    if (poll(&ready, 1, 3000) <= 0 || !(ready.revents & POLLIN))
        log_msg("SM-T733 console unavailable, check pstore");
    close(notify[0]);
    if (diagnostic) {
        log_msg("SM-T733 diagnostic mode, no mounts");
        for (;;) pause();
    }
    if (strstr(args, "t733.probe=1")) {
        log_msg("SM-T733 probe: 5s ACM window before mounting the OS");
        sleep(5);
    }
    return 0;
}
#endif

int main(int argc, char **argv)
{
    if (argc != 2)
        return 2;
    kmsg_fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    if (!strcmp(argv[1], "early")) {
#ifdef T733_DEBUG
        return start_console();
#else
        return 0;
#endif
    }
    if (!strcmp(argv[1], "host-mounted")) {
        t733_clock();
        execl("/t733-bluetooth", "t733-bluetooth", NULL);
        return fail("Cannot start Bluetooth setup");
    }
    if (!strcmp(argv[1], "fatal")) {
        log_msg("Returning to recovery in 60s");
        sleep(60);
        sync();
        recovery();
        return 1;
    }
    return 2;
}
