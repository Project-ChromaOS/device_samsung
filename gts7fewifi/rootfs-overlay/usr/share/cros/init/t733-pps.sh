#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# TCPM online: 0 disconnected, 1 fixed, 2 programmable. Units: uV, uA, deci-C.
set -u

eligible() {
    local types temp voltage current capacity mode
    read -r types <"$port/usb_type" &&
        [[ $types == *'[PD_PPS]'* || $types == *'[PD_PPS_SPR_AVS]'* ]] &&
        read -r mode <"$pump/charge_mode" && [[ $mode == off ]] &&
        read -r temp <"$battery/temp" && [[ $temp =~ ^[0-9]+$ ]] &&
        read -r capacity <"$battery/capacity" && [[ $capacity =~ ^[0-9]+$ ]] &&
        read -r voltage <"$port/voltage_now" && [[ $voltage =~ ^[0-9]+$ ]] &&
        read -r current <"$port/current_now" && [[ $current =~ ^[0-9]+$ ]] &&
        ((temp >= 100 && temp < 400 && capacity < 90 &&
          voltage >= 5000000 && voltage <= 9000000 && current >= 500000))
}

fixed() {
    local state
    if read -r state <"$port/online" && [[ $state == 2 ]]; then
        echo 1 >"$port/online" || return 1
    fi
}

renew() {
    local state min max voltage
    read -r state <"$port/online" || return 1
    if [[ $state == 1 ]]; then
        echo 2 >"$port/online" || return 1
        read -r state <"$port/online" || return 1
    fi
    [[ $state == 2 ]] || return 1
    read -r min <"$port/voltage_min" && read -r max <"$port/voltage_max" &&
        [[ $min =~ ^[0-9]+$ && $max =~ ^[0-9]+$ ]] &&
        ((min <= 8600000 && max >= 8600000)) || return 1
    # A repeated voltage request renews the PPS contract, including at steady load.
    echo 8600000 >"$port/voltage_now" || return 1
    read -r state <"$port/online" && [[ $state == 2 ]] &&
        read -r voltage <"$port/voltage_now" && [[ $voltage == 8600000 ]]
}

tick() {
    local state partner
    read -r state <"$port/online" || return 1
    case $state in
        0) failed=0; supply_id= ;;
        1|2)
            # Keep negotiation errors sticky for this source only. At a
            # four-second interval we may miss an entire unplug/reconnect.
            partner=$(stat -Lc %i "${partner_path:-/sys/class/typec/port0-partner}" 2>/dev/null) || partner=
            if [[ -n $partner && $partner != "${supply_id:-}" ]]; then
                supply_id=$partner
                failed=0
            fi
            if ((failed)) || ! eligible; then
                fixed
            elif ! renew; then
                failed=1
                fixed
            fi ;;
    esac
}

main() {
    local port pump failed=0 supply_id= battery=/sys/class/power_supply/sm5714-battery
    shopt -s nullglob
    while :; do
        for port in /sys/class/power_supply/tcpm-source-psy-*-0033; do
            for pump in /sys/bus/i2c/drivers/sm5440/*-0063; do
                trap 'fixed; exit 0' TERM INT
                while [[ -f $port/online && -f $pump/charge_mode ]]; do
                    tick || failed=1
                    sleep 4
                done
                fixed
                trap - TERM INT
                failed=0
                supply_id=
            done
        done
        sleep 5
    done
}

if [[ ${BASH_SOURCE[0]} == "$0" ]]; then main; fi
