#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Android 13 in FydeOS uses three misc devices on the vendor kernel. The
# mainline binderfs nodes cannot be relabelled underneath the ARC /dev tmpfs.
# Use the stock symlinks after restorecon. Keep the OCI config on read-only ROOT-A.
set -euo pipefail

prepare_init() {
    local init=$1
    [[ $(grep -cx '    mkdir /dev/binderfs' "$init") == 1 ]] || return 1
    [[ $(grep -cx '    chmod 0755 /dev/binderfs' "$init") == 1 ]] || return 1
    local name
    for name in binder hwbinder vndbinder; do
        grep -Fxq "    symlink /dev/binderfs/$name /dev/$name" "$init" || return 1
    done
    sed -e 's|^    mkdir /dev/binderfs$|    symlink /var/run/arc/binderfs /dev/binderfs|' \
        -e '/^    chmod 0755 \/dev\/binderfs$/d' "$init"
}

select_config() {
    local directory=$1 major=${2%%:*}
    [[ $major =~ ^[1-9][0-9]*$ && $2 == "$major:1" && $3 == "$major:2" &&
        $4 == "$major:3" ]] || return 1
    local file="$directory/t733-config-$major.json"
    [[ -f $file && ! -L $file ]] || return 1
    printf '%s\n' "$file"
}

device_id() {
    # The FydeOS coreutils build does not implement stat %Hr or %Lr.
    # Its long-standing %t/%T formats use hexadecimal, including for minors.
    local hex
    hex=$(stat -c '%t:%T' "$1") || return 1
    [[ $hex =~ ^([[:xdigit:]]{1,8}):([[:xdigit:]]{1,8})$ ]] || return 1
    printf '%d:%d\n' "$((16#${BASH_REMATCH[1]}))" "$((16#${BASH_REMATCH[2]}))"
}

main() {
    local dir=/run/t733-arc config=/opt/google/containers/android/config.json
    local init=/mnt/stateful_partition/unencrypted/android/root/system/etc/init/hw/init.rc
    local node id i variant
    local -a ids=()
    # binderfs.conf runs on the same Upstart event. Wait for that existing
    # mount, avoiding two mounts racing to allocate different sets of minors.
    for ((i=0; i<50; ++i)); do
        [[ -c /dev/binderfs/vndbinder ]] && break
        sleep 0.1
    done
    for node in /dev/binderfs/{binder,hwbinder,vndbinder}; do
        [[ -c $node ]] || { echo "Missing $node" >&2; return 1; }
        id=$(device_id "$node")
        ids+=("$id")
    done
    umask 022
    mkdir -p "$dir"
    prepare_init "$init" >"$dir/init.rc.new"
    variant=$(select_config "${config%/*}" "${ids[@]}") || {
        echo "No matching read-only ARC config for ${ids[*]}" >&2
        return 1
    }
    chmod 0644 "$dir/init.rc.new"
    mv -f "$dir/init.rc.new" "$dir/init.rc"
    if [[ ! "$config" -ef "$variant" ]]; then
        mount --bind "$variant" "$config"
    fi
    echo "T733 ARC prepared binderfs devices ${ids[*]}" > /dev/kmsg
}

if [[ ${BASH_SOURCE[0]} == "$0" ]]; then
    main
fi
