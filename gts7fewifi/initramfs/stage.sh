#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
set -euo pipefail
src=$(cd "$(dirname "$0")" && pwd)
dest=${1:?initramfs staging directory}
cc=${CROSS_COMPILE:-aarch64-linux-gnu-}gcc
flags=(-static -Os -s -Wall -Wextra -Werror)
headers=$(mktemp -d)
trap 'rm -rf "$headers"' EXIT
# The only host headers needed by this ARM64 program are the BlueZ API.
ln -s "${BLUEZ_INCLUDE:-/usr/include/bluetooth}" "$headers/bluetooth"
"$cc" "${flags[@]}" -I"$headers" "$src/t733-bluetooth.c" -o "$dest/t733-bluetooth"
case ${T733_DEBUG:-0} in
    0) ;;
    1)
        "$cc" "${flags[@]}" "$src/t733-control.c" -o "$dest/t733-control"
        flags+=(-DT733_DEBUG=1)
        ;;
    *) echo "T733_DEBUG must be 0 or 1" >&2; exit 2 ;;
esac
"$cc" "${flags[@]}" "$src/device-init.c" -o "$dest/device-init"
fw=tsp_focaltech/ft8203_gts7xllite.bin
install -Dm644 "$src/../firmware/$fw" "$dest/lib/firmware/$fw"
# Keep the backing filesystem in the original namespace for the shutdown flush.
touch "$dest/private-host"
