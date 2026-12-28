#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail
umask 077
grep -aq 'samsung,gts7fewifi' /proc/device-tree/compatible
# A second MPSS boot can take down the audio DSP on this firmware. Multiple
# LOC sessions are fine. Leave this marker in tmpfs even after post-stop.
started=/run/t733-mpss-started
if [[ -e $started ]]; then
    echo 'MPSS already started this boot. Reboot before starting GNSS again.' >&2
    exit 1
fi
modprobe rmtfs_mem
[[ -c /dev/qcom_rmtfs_mem1 ]]
root=/run/t733-gnss
install -d -m700 "$root"
# Match UFS rather than relying on SCSI probe order. Reject duplicates.
for part in /sys/class/block/sd*/partition; do
    sys=${part%/partition}
    [[ $(readlink -f "$sys") == */1d84000.ufshc/* ]] || continue
    name=$(sed -n 's/^PARTNAME=//p' "$sys/uevent")
    case $name in
        modemst1|modemst2|fsc|fsg)
            block=/dev/${sys##*/}
            [[ -b $block ]]
            ln -s "$block" "$root/$name" ;;
    esac
done
for name in modemst1 modemst2 fsc fsg; do [[ -b $root/$name ]]; done
for rp in /sys/class/remoteproc/remoteproc*; do
    if grep -q 'sc7280-mpss-pas' "$rp/device/modalias"; then
        [[ $(cat "$rp/state") == offline ]]
        [[ $(cat "$rp/firmware") == qcom/sm7325/samsung/gts7fewifi/modem.mbn ]]
        test -s /lib/firmware/qcom/sm7325/samsung/gts7fewifi/modem_pr/so/544_0_0.mbn
        initctl start t733-tqftpserv
        /usr/sbin/t733-wait-tqftp
        if [[ ! -d /run/t733-position-request ]]; then
            modprobe gnss_qcom_loc dedicated_mpss=1
            printf 'nmea\n' >"$root/mode"
        else
            [[ ! -e /dev/gnss0 ]]
            printf 'position\n' >"$root/mode"
        fi
        [[ $(initctl status t733-tqftpserv) == *start/running* ]]
        mkdir -m700 "$started"
        exec /usr/sbin/t733-rmtfs -r -P -o "$root" -s
    fi
done
echo 'No SM7325 MPSS remote processor' >&2
exit 1
