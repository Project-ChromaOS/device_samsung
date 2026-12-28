#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# The SM-T733 firmware boots from the FAT32 payload in Samsung BOOT.
# Hardware Tuner queries GRUB on the unused Pi disk's FAT16 ESP. Prevent a
# dirty bit after resets by setting just that loop partition read-only,
# for this boot. Do not edit the GPT, the filesystem or the updater.
set -euo pipefail
export PATH=/usr/sbin:/usr/bin:/sbin:/bin

legacy_esp_layout() {
    local disk=$1 mounts=$2 args=$3 key
    for key in chroma.partlabel=userdata chroma.fstype=ext4 \
               chroma.img=/fydeos/fydeos.img chroma.rootpart=3; do
        [[ " $args " == *" $key "* ]] || return 1
    done
    [[ $(< "$disk/loop0p1/start") == 11571200 &&
       $(< "$disk/loop0p3/start") == 5992448 &&
       $(< "$disk/loop0p3/size") == 5578752 &&
       $(< "$disk/loop0p12/start") == 282624 &&
       $(< "$disk/loop0p12/size") == 131072 &&
       $(< "$disk/loop0p12/partition") == 12 ]] || return 1
    grep -Fxq 'PARTNAME=STATE' "$disk/loop0p1/uevent" || return 1
    grep -Fxq 'PARTNAME=ROOT-A' "$disk/loop0p3/uevent" || return 1
    grep -Fxq 'PARTNAME=EFI-SYSTEM' "$disk/loop0p12/uevent" || return 1
    awk '
        $1=="/dev/loop0p3" && $2=="/" && $3=="ext4" && $4~/^ro,/ {root=1}
        $1=="/dev/loop0p1" && $2=="/mnt/stateful_partition" && $3=="ext4" && $4~/^rw,/ {state=1}
        $1=="/dev/loop0p12" {busy=1}
        END {exit !(root && state && !busy)}
    ' "$mounts"
}

protect_legacy_esp() {
    local dev=/dev/loop0p12 disk=/sys/class/block/loop0
    if [[ ! -b $dev || -L $dev ]] ||
       ! legacy_esp_layout "$disk" /proc/mounts "$(< /proc/cmdline)"; then
        echo 'T733 skipped legacy ESP on a different layout or active mount'
        return 0
    fi
    local major minor ro
    IFS=: read -r major minor <"$disk/loop0p12/dev" || return 1
    [[ $major == 7 && $minor =~ ^[1-9][0-9]*$ ]] || return 1
    [[ $(stat -c '%t:%T' "$dev") == "$(printf '%x:%x' "$major" "$minor")" ]] || return 1
    [[ $(< "$disk/ro") == 0 && $(< "$disk/loop0p1/ro") == 0 ]] || return 1
    # Check the device number too, in case it was mounted through an alias.
    awk -v id="$major:$minor" '$3 == id {busy=1} END {exit (busy || !NR)}' \
        /proc/self/mountinfo || return 1
    read -r ro <"$disk/loop0p12/ro" || return 1
    if [[ $ro == 0 ]]; then
        /sbin/blockdev --setro "$dev" || return 1
    fi
    [[ $(< "$disk/loop0p12/ro") == 1 && $(< "$disk/ro") == 0 &&
       $(< "$disk/loop0p1/ro") == 0 ]] || return 1
    echo 'T733 legacy EFI-SYSTEM is read-only, STATE remains writable'
}

if [[ $BASH_SOURCE == "$0" ]]; then
    protect_legacy_esp
fi
