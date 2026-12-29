#!/bin/bash
set -euo pipefail
umask 022
export PATH=/usr/sbin:/usr/bin:/sbin:/bin:/usr/local/bin
check=$(dirname "$0")/verify-linux.py
lib=$(dirname "$(dirname "$(command -v cros-container-bootstrap)")")/lib/cros-container
[[ -r $lib/mapped.conf && ! -e /run/test-linux && -r $check ]]
test "$(readlink /proc/self/ns/mnt)" != "$(readlink /proc/1/ns/mnt)"
work=/run/test-linux
mkdir -m 700 "$work"
mount -t tmpfs -o mode=710,gid=1000,nosuid,nodev,noexec tmpfs "$work"
server= daemon= bus= stage=
cleanup() {
    result=$?
    set +e
    # Let the owner close outstanding USB leases before unmounting its tmpfs.
    if [[ $daemon ]]; then
        kill "$daemon" 2>/dev/null
        wait "$daemon" 2>/dev/null
    fi
    if [[ $daemon && -r /run/cros-container/anchor.pid ]]; then
        python3 -IB -c 'import sys; sys.path.insert(0,sys.argv[1]); from mapped import MappedContainerManager; MappedContainerManager().stop()' "$lib"
    fi
    for child in "$server" "$bus"; do
        if [[ $child ]]; then kill "$child" 2>/dev/null; fi
    done
    if ((result)); then tail -55 "$work/daemon.log"; fi
    if [[ "${hardware:-}" == yes && -f $work/daemon.log ]]; then
        grep -iE 'audio|cras|alsa|pulse|failed|denied|Linux files:' "$work/daemon.log" | tail -25
    fi
    if [[ $stage ]]; then
        umount /mnt/stateful_partition
        if [[ $stage = /mnt/stateful_partition/.t733-test-???????? && -d $stage && ! -L $stage ]] &&
            ! grep -Fq "$stage/" /proc/self/mountinfo; then
            rm -rf --one-file-system -- "$stage"
        fi
    fi
    umount -l "$work"
    rmdir "$work"
    echo "Linux test status=$result"
}
trap cleanup EXIT
if [[ " $* " == *" --hardware "* ]]; then hardware=yes; fi
if [[ " $* " == *" --cached "* ]]; then
    [[ $(cat /proc/1/comm) == bash && -b /dev/vda1 && -e /dev/ttyAMA0 ]]
    grep -q '^/dev/vda1 /mnt/stateful_partition ' /proc/mounts
else
    stage=$(mktemp -d /mnt/stateful_partition/.t733-test-XXXXXXXX)
    mount --bind "$stage" /mnt/stateful_partition
fi
mount -t tmpfs -o mode=755,nosuid,nodev tmpfs /home
for directory in /run/cros-container /run/cros-debian13 /run/imageloader; do
    mkdir -p "$directory"
    mount -t tmpfs -o mode=755,nosuid,nodev tmpfs "$directory"
done
export DBUS_SYSTEM_BUS_ADDRESS=unix:path=$work/bus
cat >"$work/test.conf" <<'BUS'
<busconfig>
  <type>system</type>
  <listen>unix:path=/run/test-linux/bus</listen>
  <auth>EXTERNAL</auth>
  <policy context="default">
    <allow user="root"/>
    <allow user="chronos"/>
    <allow send_destination="org.freedesktop.DBus"/>
    <allow send_requested_reply="true"/>
    <allow receive_sender="*"/>
  </policy>
  <include>/etc/dbus-1/system.d/org.chromium.VmCicerone.conf</include>
  <include>/etc/dbus-1/system.d/org.chromium.VmConcierge.conf</include>
  <include>/etc/dbus-1/system.d/org.chromium.DlcService.conf</include>
  <include>/etc/dbus-1/system.d/org.chromium.Seneschal.conf</include>
  <policy user="root">
    <allow own="*"/>
    <allow send_destination="*"/>
    <allow send_type="signal"/>
  </policy>
</busconfig>
BUS
bus=$(dbus-daemon --config-file="$work/test.conf" --fork --print-pid)
touch "$work/isolated"
python3 -IBu "$check" --serve &
server=$!
python3 -IBu "$lib/cros_containerd.py" >"$work/daemon.log" 2>&1 &
daemon=$!
python3 -IBu "$check" "$@"
! grep -E 'Traceback|Exception in|UpdateApplicationList error|app watch error' "$work/daemon.log"
