// SPDX-License-Identifier: GPL-2.0-only
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include "translate.h"

#define MODULE "modem_pr/so/544_0_0.mbn"
#define FIRMWARE "/lib/firmware/qcom/sm7325/samsung/gts7fewifi/" MODULE
#define PROBE "/run/t733-gnss/server_check.txt"

/* Accept only the literal names seen during SM-T733 startup. No path from
 * a request is ever passed to open(). The server check lives in tmpfs.
 */
int normalize_and_sanitize_path(const char *path, char *out, size_t size)
{
    if (!path || !out || strlen(path) >= size ||
        (strcmp(path, "/readonly/firmware/image/" MODULE) &&
         strcmp(path, "/readwrite/server_check.txt")))
        return -1;
    strcpy(out, path);
    return 0;
}

int translate_open(const char *path, int flags)
{
    if (!strcmp(path, "/readonly/firmware/image/" MODULE) && flags == O_RDONLY)
        return open(FIRMWARE, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (!strcmp(path, "/readwrite/server_check.txt") &&
        (flags == O_RDONLY || flags == (O_WRONLY | O_CREAT)))
        return open(PROBE, flags | O_NOFOLLOW | O_CLOEXEC, 0600);
    errno = ENOENT;
    return -1;
}
