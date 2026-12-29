#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Prepended to the two one-shot QEMU guest programs. Never run on the host.
[[ $$ == 1 && -e /sys/block/vda && -e /dev/ttyAMA0 ]] || exit 2
power_off_guest() {
    local rc=$? hold
    # SysRq queues power-off asynchronously. Starting an external command
    # afterwards can fault in /bin/sleep while virtio is already stopping.
    sleep 15 &
    hold=$!
    sync
    sleep 2
    echo "Guest exiting, status=$rc"
    echo o >/proc/sysrq-trigger
    wait "$hold"
}
trap power_off_guest EXIT
