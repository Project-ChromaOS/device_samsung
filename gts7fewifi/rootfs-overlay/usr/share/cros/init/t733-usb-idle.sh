#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# powerd watches its writable preferences. The board default of zero lets
# powerd restore the idle action when the override disappears. Screen
# dimming, screen off, the power button and critical battery handling stay on.
set -u

# A powered display can initially be the USB host. Linux can only drive
# DisplayPort as DFP. Ask for a data swap, leaving the power role alone.
dock_attempts=0
dock_id=
check_display_role() {
    local state=$1 sys=${2:-/sys} mode vdo partner
    local role=$sys/class/typec/port0/data_role
    if [[ ! -d $sys/class/typec/port0-partner ]]; then
        dock_attempts=0
        dock_id=
        return 0
    fi
    [[ $state != configured && $state != suspended && -r $role ]] || return 0
    [[ $(<"$role") == 'host [device]' ]] || return 0
    # A short unplug may fall entirely between two polls. Each partner
    # registration gets a new sysfs directory and a fresh retry budget.
    partner=$(stat -Lc %i "$sys/class/typec/port0-partner" 2>/dev/null) || return 0
    if [[ $partner != "$dock_id" ]]; then
        dock_id=$partner
        dock_attempts=0
    fi
    ((dock_attempts < 3)) || return 0
    for mode in "$sys"/bus/typec/devices/port0-partner.*; do
        [[ -r $mode/svid && -r $mode/vdo && $(<"$mode/svid") == ff01 ]] || continue
        vdo=$(<"$mode/vdo")
        [[ $vdo =~ ^0x[[:xdigit:]]{8}$ ]] && ((vdo & 1)) || continue
        [[ $(stat -Lc %i "$sys/class/typec/port0-partner" 2>/dev/null) == "$partner" ]] || return 0
        dock_attempts=$((dock_attempts + 1))
        echo host >"$role" || echo 'T733 display data swap refused' >&2
        break
    done
}

update_idle_pref() {
    local state=$1 pref=$2 target=$3
    case "$state" in
        configured|suspended)
            # A link into /run cannot keep a subsequent boot awake. Respect
            # any existing administrator preference, even a dangling link.
            if [[ ! -e $pref && ! -L $pref ]]; then
                ln -sT "$target" "$pref" || return 1
                echo "T733 USB host connected, holding idle suspend"
            fi
            ;;
        *)
            if [[ -L $pref && $(readlink "$pref") == "$target" ]]; then
                rm -f "$pref" || return 1
                echo "T733 USB host detached, released idle suspend"
            fi
            ;;
    esac
}

main() {
    local pref=/var/lib/power_manager/disable_idle_suspend
    local target=/run/t733-usb-idle state udc
    umask 022
    printf '1\n' > "$target" || return 1
    # A prior unclean shutdown can leave a dangling marker. Recreate the
    # link so powerd observes the change even if it started before us.
    update_idle_pref detached "$pref" "$target" || return 1
    trap 'update_idle_pref detached "$pref" "$target"; exit 0' TERM INT
    while :; do
        state=detached
        if read -r udc 2>/dev/null </sys/kernel/config/usb_gadget/t733/UDC &&
                [[ -n $udc ]]; then
            read -r state 2>/dev/null <"/sys/class/udc/$udc/state" || state=detached
        fi
        update_idle_pref "$state" "$pref" "$target" || return 1
        check_display_role "$state"
        sleep 2
    done
}

if [[ ${BASH_SOURCE[0]} == "$0" ]]; then
    main
fi
