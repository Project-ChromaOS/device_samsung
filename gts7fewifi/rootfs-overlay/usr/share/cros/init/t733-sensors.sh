#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Keep per-board sensor calibration out of both the image and the writable OS.
set -euo pipefail
umask 077

t733_sensor_registry() (
    local root=$1 dev=/dev/sda5 mnt="$1/persist" dst="$1/sensors/registry"
    local f name count=0 src
    grep -qx 'PARTNAME=persist' /sys/class/block/sda5/uevent
    [[ $(cat /sys/class/block/sda5/size) == 65536 ]]
    mkdir -p "$mnt" "$dst/registry" "$root"/{socinfo,acdb,dsp/adsp,sensors/config}
    mount -t ext4 -o ro,noload,noexec,nodev,nosuid "$dev" "$mnt"
    trap 'umount "$mnt"' EXIT
    src=$mnt/sensors/registry
    [[ -d "$src/registry" && ! -L $mnt/sensors && ! -L $src && ! -L $src/registry ]]
    for name in sns_reg_config sns_reg_version; do
        [[ -f "$src/$name" && ! -L $src/$name ]]
        cp "$src/$name" "$dst/$name"
    done
    for f in "$src"/registry/*; do
        name=${f##*/}
        [[ -f $f && ! -L $f && $name =~ ^[A-Za-z0-9_.-]+$ ]] || continue
        (( ++count <= 1024 ))
        cp "$f" "$dst/registry/$name"
    done
    [[ -s $dst/registry/lsm6dso_0_platform.config && -s $dst/registry/sns_reg_config ]]
    umount "$mnt"
    trap - EXIT
    rmdir "$mnt"

    # The RPC server exposes soc0 under a virtual /sys. Preserve the existing
    # registry and leave config empty, so SSC can start without writing persist.
    sed 's|/sys/class/sensors/ssc_core/|/sys/devices/soc0/|g' "$dst/sns_reg_config" > "$root/sensors/sns_reg.conf"
    cp "$root/sensors/sns_reg.conf" "$dst/sns_reg_config"
    # SM-T733 revision 2, as reported by the stock boot chain in recovery.
    printf 'IDP\n' > "$root/socinfo/hw_platform"
    printf 'Unknown\n' > "$root/socinfo/platform_subtype"
    printf '0\n' > "$root/socinfo/platform_subtype_id"
    printf '65536\n' > "$root/socinfo/platform_version"
    printf '475\n' > "$root/socinfo/soc_id"
    printf '2\n' > "$root/socinfo/ssc_hw_rev"
    printf '0\n' > "$root/socinfo/ssc_mode"
    echo "T733 SSC loaded $count sensor registry entries from read-only persist"
)

t733_sensor_cleanup() {
    trap - EXIT TERM INT
    for pid in "${client:-}" "${listener:-}"; do
        [[ -z $pid ]] || kill "$pid" 2>/dev/null || :
    done
    wait || :
    if [[ -n ${board:-} && ! -d $board/persist ]]; then
        rm -rf -- "$board"
    fi
}

t733_sensors() {
    tr '\0' '\n' </proc/device-tree/compatible | grep -qx 'samsung,gts7fewifi'
    modprobe fastrpc
    modprobe qcom-ssc-bridge
    for ((i=0; i<40; i++)); do
        [[ -c /dev/fastrpc-adsp && -c /dev/qcom-ssc ]] && break
        sleep 1
    done
    [[ -c /dev/fastrpc-adsp && -c /dev/qcom-ssc ]]
    board=$(mktemp -d /run/t733-sensors.XXXXXXXX)
    trap t733_sensor_cleanup EXIT
    trap 'exit 0' TERM INT
    t733_sensor_registry "$board"
    /usr/sbin/t733-hexagonrpcd -f /dev/fastrpc-adsp -d adsp -s -R "$board" &
    listener=$!
    /usr/sbin/t733-ssc --bridge &
    client=$!
    wait -n "$listener" "$client" || :
    exit 1
}

if [[ ${BASH_SOURCE[0]} == "$0" ]]; then
    t733_sensors
fi
