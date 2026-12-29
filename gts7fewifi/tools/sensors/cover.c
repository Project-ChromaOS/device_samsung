// SPDX-License-Identifier: GPL-2.0-only
// SM-T733: merge the W9021 display cover and the two Book Cover switches.
// No key or coordinate stream is used. Only SW_LID is exported to powerd.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/uinput.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define DISPLAY_MARKER "/run/t733-cover-display-off"

static const char *const sources[] = {
    "Wacom W9021 Digitizer", "Samsung Book Cover Switches",
};
static volatile sig_atomic_t stopping;

static void stop(int signo)
{
    (void)signo;
    stopping = 1;
}

static bool read_attr(const char *path, char *s, size_t size)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    ssize_t n = read(fd, s, size - 1);
    close(fd);
    if (n <= 0) return false;
    s[n] = 0;
    s[strcspn(s, "\n")] = 0;
    return true;
}

static bool usb_active(void)
{
    char state[48], path[128], controller[64];
    if (!read_attr("/sys/kernel/config/usb_gadget/t733/UDC", controller, sizeof(controller)) ||
        !controller[0] || strchr(controller, '/'))
        return false;
    snprintf(path, sizeof(path), "/sys/class/udc/%s/state", controller);
    return read_attr(path, state, sizeof(state)) &&
           (!strcmp(state, "configured") || !strcmp(state, "suspended"));
}

static int find_switch(const char *source)
{
    for (int i = 0; i < 32; i++) {
        char path[96], name[96];
        snprintf(path, sizeof(path), "/sys/class/input/event%d/device/name", i);
        if (!read_attr(path, name, sizeof(name)) || strcmp(name, source)) continue;
        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) continue;
        unsigned long types = 1UL << EV_SW;
        struct input_mask mask = { .type = 0, .codes_size = sizeof(types),
                                   .codes_ptr = (uintptr_t)&types };
        unsigned long bits = 0;
        if (ioctl(fd, EVIOCGNAME(sizeof(name)), name) > 0 && !strcmp(name, source) &&
            ioctl(fd, EVIOCGBIT(EV_SW, sizeof(bits)), &bits) >= 0 &&
            (bits & (1UL << SW_MACHINE_COVER)) && !ioctl(fd, EVIOCSMASK, &mask))
            return fd;
        close(fd);
    }
    return -1;
}

static int create_lid(void)
{
    struct uinput_setup setup = {
        .name = "SM-T733 Lid Switch",
        .id = { .bustype = BUS_HOST, .vendor = 0x04e8, .product = 0x0733 },
    };
    int fd = open("/dev/uinput", O_WRONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return -1;
    if (ioctl(fd, UI_SET_EVBIT, EV_SW) || ioctl(fd, UI_SET_SWBIT, SW_LID) ||
        ioctl(fd, UI_DEV_SETUP, &setup) || ioctl(fd, UI_DEV_CREATE)) {
        close(fd);
        return -1;
    }
    return fd;
}

static int report_lid(int fd, bool closed)
{
    struct input_event ev[] = {
        {.type = EV_SW, .code = SW_LID, .value = closed},
        {.type = EV_SYN, .code = SYN_REPORT},
    };
    return write(fd, ev, sizeof(ev)) == sizeof(ev) ? 0 : -1;
}

static bool powerd(const char *method, const char *arg)
{
    int status;
    pid_t child = fork();
    if (child < 0) return false;
    if (!child) {
        int fd = open("/dev/null", O_WRONLY);
        if (fd >= 0) dup2(fd, STDOUT_FILENO);
        execl("/usr/bin/dbus-send", "dbus-send", "--system", "--print-reply",
              "--reply-timeout=1500", "--dest=org.chromium.PowerManager",
              "/org/chromium/PowerManager", method, arg, (char *)NULL);
        _exit(127);
    }
    while (waitpid(child, &status, 0) < 0)
        if (errno != EINTR) return false;
    return WIFEXITED(status) && !WEXITSTATUS(status);
}

static bool force_off(bool off)
{
    if (off) {
        // Upstart can restart us while powerd still holds the previous override.
        int fd = open(DISPLAY_MARKER, O_CLOEXEC | O_CREAT | O_WRONLY | O_NOFOLLOW, 0600);
        if (fd < 0) return false;
        close(fd);
    }
    if (!powerd("org.chromium.PowerManager.SetBacklightsForcedOff",
                off ? "boolean:true" : "boolean:false"))
        return false;
    if (!off) unlink(DISPLAY_MARKER);
    return true;
}

enum action { OPEN, DISPLAY_OFF, SUSPEND };

static enum action lid_action(bool wacom, bool pogo, bool usb, int64_t now,
                              int64_t *last_host)
{
    if (usb) *last_host = now;
    if (!wacom && !pogo) return OPEN;
    // Chrome's initial policy can still be lid_closed=shutdown at login.
    // Use elapsed time, not a poll count, even if the input devices are busy.
    return (now < 30000 || now - *last_host < 3000) ? DISPLAY_OFF : SUSPEND;
}

int main(void)
{
    struct pollfd inputs[2] = {{.fd = -1, .events = POLLIN}, {.fd = -1, .events = POLLIN}};
    bool closed[2] = {false, false}, lid = false;
    bool dark = false;
    int64_t last_host = 0;
    int fd = create_lid();
    if (fd < 0) { perror("create lid"); return 1; }
    signal(SIGINT, stop);
    signal(SIGTERM, stop);
    setvbuf(stdout, NULL, _IOLBF, 0);
    while (!stopping) {
        for (int i = 0; i < 2; i++) {
            struct pollfd *p = &inputs[i];
            if (p->fd < 0) p->fd = find_switch(sources[i]);
            if (p->fd < 0) continue;
            unsigned long bits = 0;
            // EVIOCGSW atomically retrieves and consumes pending switch events.
            if ((p->revents & (POLLERR | POLLHUP | POLLNVAL)) ||
                ioctl(p->fd, EVIOCGSW(sizeof(bits)), &bits) < 0) {
                close(p->fd);
                p->fd = -1;
                closed[i] = false;
                continue;
            }
            closed[i] = !!(bits & (1UL << SW_MACHINE_COVER));
        }
        struct timespec ts;
        if (clock_gettime(CLOCK_BOOTTIME, &ts)) break;
        int64_t now = (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
        enum action action = lid_action(closed[0], closed[1], usb_active(), now, &last_host);
        if (action == DISPLAY_OFF && !dark) {
            dark = force_off(true);
            if (dark) printf("cover closed, display off (wacom=%d pogo=%d)\n",
                             closed[0], closed[1]);
        }
        if (lid != (action == SUSPEND)) {
            lid = action == SUSPEND;
            if (report_lid(fd, lid)) { perror("lid switch"); break; }
            printf("powerd lid closed=%d\n", lid);
        }
        if (action != DISPLAY_OFF && (dark || access(DISPLAY_MARKER, F_OK) == 0) &&
            force_off(false)) {
            dark = false;
            if (action == OPEN)
                powerd("org.chromium.PowerManager.HandleUserActivity", "int32:0");
            puts("released display override");
        }
        int ret = poll(inputs, 2, 1000);
        if (ret < 0 && errno != EINTR) break;
        if (ret > 0) usleep(50000);
    }
    if (dark) force_off(false);
    ioctl(fd, UI_DEV_DESTROY);
    close(fd);
    return stopping ? 0 : 1;
}
