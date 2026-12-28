// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <cstdio>
#include <cstring>
#include <unistd.h>

// Check the actual process before opening the installed module.
inline bool cameraSandbox()
{
    if (getuid() != 603 || geteuid() != 603 || getgid() != 603 || getegid() != 603)
        return false;
    FILE *proc = fopen("/proc/self/status", "r");
    if (!proc) return false;
    char line[1024];
    int nnp = -1, seccomp = -1;
    while (fgets(line, sizeof(line), proc)) {
        if (!strncmp(line, "NoNewPrivs:", 11)) sscanf(line, "NoNewPrivs: %d", &nnp);
        if (!strncmp(line, "Seccomp:", 8)) sscanf(line, "Seccomp: %d", &seccomp);
    }
    fclose(proc);
    if (nnp != 1 || seccomp != 2) return false;
    proc = fopen("/proc/self/mountinfo", "r");
    if (!proc) return false;
    bool isolated = false;
    while (fgets(line, sizeof(line), proc))
        if (strstr(line, " /sys/bus/nvmem/devices ro,nosuid,nodev,noexec,") &&
            strstr(line, " - tmpfs ")) isolated = true;
    fclose(proc);
    if (!isolated) return false;
    puts("PASS Camera3 UID/GID 603, NoNewPrivs 1, Seccomp 2 and isolated NVMEM");
    return true;
}
