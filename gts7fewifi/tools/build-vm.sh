#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Use local x86_64 KVM to run the loop-mount build without sudo on the host.
set -euo pipefail
cd "$(dirname "$0")/../../.."
src=$PWD/device_samsung/gts7fewifi/tools/vm
base=$PWD/artifacts/tmp
out=$PWD/artifacts/output
host=$PWD/toolchains/host/usr
kernel=/usr/lib/modules/$(uname -r)/vmlinuz
[[ -r $kernel && -r /dev/kvm && -w /dev/kvm ]]
mkdir -p "$base" "$out" records/logs
exec 9>"$base/vm-build.lock"
flock -n 9 || { echo 'Build VM workspace is busy' >&2; exit 1; }
work=$(mktemp -d "$base"/t733-vm.XXXXXXXX)
trap 'rm -rf "$work"' EXIT
mkdir -p "$work/root"/{dev,etc,output,proc,run,source,sys,tmp,usr}
opts=()
share=
case ${1:-} in
    --verify-only)
        touch "$work/root/verify-only"
        output=$out/release
        share=,readonly=on
        test -s "$output/SHA256SUMS.raw"
        ;;
    '')
        sha256sum -c records/progress/pi5-raw.sha256
        output=$work/output
        mkdir "$output"
        opts+=(-drive "file=$base/pi5.raw,if=virtio,readonly=on,format=raw")
        ;;
    *) echo 'Usage: build-vm.sh [--verify-only]' >&2; exit 2 ;;
esac
# Each VM gets fresh scratch space. Leftovers from another build can consume
# more space than the raw disk, its staged copy and the Pi 5 source together.
truncate -s 54G "$work/build.ext4"
mkfs.ext4 -q -F "$work/build.ext4"
(
    cd "$work/root"
    cc -Wall -Wextra -Werror -static -Os "$src/init.c" -o init
    cp "$src/build.sh" .
    for f in netfs 9pnet 9pnet_virtio 9p loop; do
        module=$(modinfo -n "$f")
        case $module in
            *.zst) zstd -dc "$module" >"$f" ;;
            *.xz) xz -dc "$module" >"$f" ;;
            *.ko) cp "$module" "$f" ;;
            *) echo "Unsupported module $module" >&2; exit 1 ;;
        esac
    done
    for f in bin lib lib64 sbin; do ln -s "usr/$f" "$f"; done
    ln -s /proc/mounts etc/mtab
    printf 'ext4\n' >etc/filesystems
    find . -print0 | cpio --quiet -o -0 -H newc >../vm.cpio
)
log=$(mktemp records/logs/kvm-XXXXXXXX)
echo "Build log in $log"
LD_LIBRARY_PATH=$host/lib "$host/bin/qemu-system-x86_64" -L "$host/share/qemu" \
    -accel kvm -cpu host -smp 4 -m 2700 -nographic -no-reboot -nic none -monitor none \
    -kernel "$kernel" -initrd "$work/vm.cpio" -append 'console=ttyS0 quiet panic=1' \
    -drive "file=$work/build.ext4,if=virtio,format=raw" "${opts[@]}" \
    -virtfs local,path=/usr,mount_tag=usr,security_model=none,readonly=on \
    -virtfs "local,path=$PWD,mount_tag=source,security_model=none,readonly=on" \
    -virtfs "local,path=$output,mount_tag=output,security_model=none$share" |& tee "$log"
grep -aq '^VM_EXIT=0[[:space:]]*$' "$log"
grep -aq '^ALL VERIFICATION CHECKS PASSED' "$log"
if grep -aiE 'kernel panic|I/O error|EXT4-fs error' "$log"; then exit 1; fi
if [[ ! -e $work/root/verify-only ]]; then
    (cd "$output" && grep '  esp/' SHA256SUMS.raw | sha256sum --check -)
    [[ $(pigz -dc "$output/fydeos/fydeos.img.gz" | sha256sum | cut -d' ' -f1) == \
        $(awk '$2=="fydeos/fydeos.img"{print $1}' "$output/SHA256SUMS.raw") ]]
    # Keep the last usable output in case the final move fails.
    if [[ -d $out/release ]]; then
        previous=$(mktemp -d "$out"/previous.XXXXXXXX)
        mv "$out/release" "$previous/"
        echo "Previous release in $previous"
    fi
    mv "$output" "$out/release"
fi
