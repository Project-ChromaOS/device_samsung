#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Called after process_killer by chromeos_shutdown. FydeOS mounts the
# Android overlays and several stateful bind mounts outside its standard
# ChromeOS unmount list. Remove the consumers before their backing stores.
arc=/mnt/stateful_partition/unencrypted/android
for path in /tmp/grub_mnt \
            /usr/share/fydeos-backup /usr/share/fydeos-ota-checker \
            /usr/share/hwtuner-script \
            /opt/google/containers/android/nb \
            /opt/google/containers/android/vendor \
            /opt/google/containers/android/rootfs/root \
            "$arc/vendor_rw" "$arc/vendor" "$arc/root_rw" "$arc/root"
do
    if mountpoint -q "$path"; then
        umount -n "$path" || echo "t733: could not unmount $path" >&2
    fi
done
