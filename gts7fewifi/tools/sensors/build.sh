#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Build three independent programs. The FastRPC listener is GPL-3.0-or-later.
set -euo pipefail
cd "$(dirname "$0")/../../../.."
src=$PWD/device_samsung/gts7fewifi/tools/sensors
overlay=$PWD/device_samsung/gts7fewifi/rootfs-overlay/usr
hex=$PWD/device_samsung/gts7fewifi/third_party/hexagonrpc
commit=3702396f3ef64a9e56af3aabc4d926f7007dd7ea
work=$(mktemp -d "$PWD/artifacts/tmp/ssc-build.XXXXXXXX")
trap 'rm -rf -- "$work"' EXIT
cc=${CROSS_COMPILE:-aarch64-linux-gnu-}gcc
flags=(-static -Os -s -Wall -Wextra -Werror -fstack-protector-strong -D_FORTIFY_SOURCE=2)
lic=$overlay/share/licenses/t733-hexagonrpcd
mkdir -p "$lic" "$overlay/sbin" "$work/src"
tar --format=gnu --sort=name --mtime=@0 --owner=0 --group=0 -cf "$work/upstream.tar" -C "$hex" .
tar -xf "$work/upstream.tar" -C "$work/src"
(
    cd "$work/src"
    patch --batch -p1 <"$src/hexagonrpc-registry.patch"
    "$cc" "${flags[@]}" -Wno-unused-parameter -Iinclude \
        libhexagonrpc/{error,handle,hexagonrpc,interface/remotectl,session}.c \
        hexagonrpcd/{apps_mem,apps_std,interface/{adsp_default_listener,adsp_listener,apps_mem,apps_std}}.c \
        hexagonrpcd/{hexagonfs,hexagonfs_mapped,hexagonfs_plat_subtype_name,hexagonfs_virt_dir}.c \
        hexagonrpcd/{iobuffer,listener,localctl,rpcd,rpcd_builder}.c \
        -pthread -o "$work/t733-hexagonrpcd"
)
"$cc" "${flags[@]}" "$src/ssc.c" -o "$work/t733-ssc"
"$cc" "${flags[@]}" "$src/cover.c" -o "$work/t733-cover"
install -m755 "$work"/t733-* "$overlay/sbin/"
install -m644 "$work/src/COPYING" "$src/hexagonrpc-registry.patch" "$src/build.sh" "$lic/"
gzip -n -c "$work/upstream.tar" > "$lic/hexagonrpc-$commit.tar.gz"
sha256sum "$overlay"/sbin/t733-{hexagonrpcd,ssc,cover}
