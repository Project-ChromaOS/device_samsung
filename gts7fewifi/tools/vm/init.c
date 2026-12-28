// SPDX-License-Identifier: GPL-2.0-only
/* Keep PID 1 and the power-off path in RAM while the build runs from 9p. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static void finish(int code)
{
    sync();
    dprintf(STDOUT_FILENO, "VM_EXIT=%d\n", code);
    reboot(RB_POWER_OFF);
    for (;;) pause();
}

static void fail(const char *what)
{
    perror(what);
    finish(1);
}

int main(void)
{
    const char *modules[] = {"netfs", "9pnet", "9pnet_virtio", "9p", "loop", NULL};
    const char *shares[] = {"/usr", "/source", "/output", NULL};
    int status;
    if (getpid() != 1) return 1;
    if (mount("devtmpfs", "/dev", "devtmpfs", 0, NULL) ||
        mount("proc", "/proc", "proc", 0, NULL) ||
        mount("sysfs", "/sys", "sysfs", 0, NULL)) fail("mount");
    for (int i = 0; modules[i]; i++) {
        int fd = open(modules[i], O_RDONLY);
        if (fd < 0 || syscall(SYS_finit_module, fd, "", 0)) fail(modules[i]);
        close(fd);
    }
    for (int i = 0; shares[i]; i++) {
        unsigned long flags = i == 2 && access("/verify-only", F_OK) ? 0 : MS_RDONLY;
        if (mount(shares[i] + 1, shares[i], "9p", flags,
                  "trans=virtio,version=9p2000.L,msize=262144")) fail(shares[i]);
    }
    if (mount("/dev/vda", "/tmp", "ext4", 0, NULL)) fail("scratch");
    pid_t pid = fork();
    if (pid < 0) fail("fork");
    if (!pid) {
        setenv("PATH", "/usr/bin:/usr/sbin", 1);
        execl("/usr/bin/bash", "bash", "/build.sh", NULL);
        perror("bash");
        _exit(127);
    }
    while (waitpid(pid, &status, 0) < 0)
        if (errno != EINTR) fail("waitpid");
    sync();
    if (umount("/tmp")) fail("umount scratch");
    for (int i = 2; i >= 0; --i)
        if (umount(shares[i])) fail(shares[i]);
    finish(WIFEXITED(status) ? WEXITSTATUS(status) : 1);
    return 0;
}
