#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Inspect the actual boot payload before installing an unattended build.
set -euo pipefail
cd "$(dirname "$0")/../../.."
p=UEFI-ChromaOS/uefi/gts7fewifi
out=artifacts/output/uefi
esp=artifacts/output/release/esp/fydeos
kernel=device_samsung/gts7fewifi/kernel
boot=$out/boot.img
work=$(mktemp -d "$PWD"/artifacts/tmp/normal-boot.XXXXXXXX)
trap 'rm -rf "$work"' EXIT
[[ $(stat -c %s "$boot") == 100663296 ]]
unpack_bootimg --boot_img "$boot" --out "$work/boot" >/dev/null
cmp "$work/boot/ramdisk" artifacts/tmp/boot/ramdisk
gzip -dc "$work/boot/kernel" | cmp - <(cat "$out/BootShim.bin" "$out/SILICIUM_UEFI.fd")
dd if="$boot" bs=1M skip=8 count=64 status=none of="$work/payload.fat"
fsck.fat -n "$work/payload.fat"
for f in Image sm7325-samsung-gts7fewifi.dtb; do
    mtype -i "$work/payload.fat" "::/fydeos/$f" | cmp - "$kernel/$f"
    cmp "$kernel/$f" "$esp/$f"
done
for f in cmdline.txt initrd-chroma.img; do
    mtype -i "$work/payload.fat" "::/fydeos/$f" | cmp - "$out/$f"
done
cmp "$out/cmdline.txt" "$p/cmdline.txt"
(cd "$out" && sha256sum --strict -c RELEASE.sha256)
entries=("$esp"/../loader/entries/*.conf)
[[ -f ${entries[0]} ]]
if grep -Ew 'cros_debug|enforcing=0|chromiumos.allow_overlayfs' "$out/cmdline.txt" "${entries[@]}"; then exit 1; fi
for arg in chroma.img=/fydeos/fydeos.img chroma.partlabel=userdata chroma.rootpart=3; do
    grep -Fwq "$arg" "$out/cmdline.txt"
done
dtb="$esp/sm7325-samsung-gts7fewifi.dtb"
venus=/soc@0/video-codec@aa00000
[[ $(fdtget -t s "$dtb" "$venus/video-encoder" compatible) == qcom,sm7325-venus-encoder ]]
read -r phandle sid mask < <(fdtget -t x "$dtb" "$venus" iommus)
[[ $sid == 2180 && $mask == 20 ]]
[[ $(fdtget -t x "$dtb" "$venus/video-encoder" iommus) == "$phandle 2184 20" ]]
if grep -Eq 't733\.(probe|diagnostic)|module_blacklist=.*venus[_-]enc' "$out/cmdline.txt"; then exit 1; fi
# The build VM and workstation produce different cpio timestamps. Compare files.
for dir in "$out" "$esp"; do
    gzip -dc "$dir/initrd-chroma.img" | cpio -it --quiet >"$work/list"
    for f in init device-init t733-bluetooth lib/firmware/tsp_focaltech/ft8203_gts7xllite.bin; do
        grep -Fxq "$f" "$work/list"
        gzip -dc "$dir/initrd-chroma.img" | cpio -i --quiet --to-stdout "$f" >"$work/check"
        [[ -s $work/check ]]
        if [[ $dir == "$out" ]]; then
            mv "$work/check" "$work/${f##*/}"
        else
            cmp "$work/check" "$work/${f##*/}"
        fi
    done
    grep -Fxq private-host "$work/list"
    if grep -E '(^|/)(test-modules(/|$)|t733-(media|audio|arc-check|control(\.real)?|lab\.tar)$)' "$work/list"; then exit 1; fi
done
sha256sum "$out/SILICIUM_UEFI.fd" "$boot"
echo "PASS normal BOOT, matching kernel and initramfs, no USB control or diagnostics"
