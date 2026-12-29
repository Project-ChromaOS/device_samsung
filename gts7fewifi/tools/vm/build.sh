#!/usr/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Only the throwaway KVM guest executes this script.
set -euo pipefail
[[ $PPID == 1 && -d /source/ChromaOS && -b /dev/vda ]]
export TMPDIR=/tmp HOME=/tmp PYTHONDONTWRITEBYTECODE=1 PYTHONUNBUFFERED=1 LC_ALL=C.UTF-8
cd /source
release=$(mktemp -d /tmp/t733-build.XXXXXXXX)
trap 'rm -rf "$release"' EXIT
if [[ -e /verify-only ]]; then
    cp -r /output/esp "$release/"
    mkdir -p "$release/fydeos"
    cp /output/SHA256SUMS.raw "$release/SHA256SUMS.txt"
    pigz -dc /output/fydeos/fydeos.img.gz |
        dd bs=1M iflag=fullblock conv=sparse of="$release/fydeos/fydeos.img" status=none
else
    digest=$(awk '$2=="artifacts/tmp/pi5.raw"{print $1}' records/progress/pi5-raw.sha256)
    [[ $digest =~ ^[a-f0-9]{64}$ ]]
    dd if=/dev/vdb of=/tmp/pi5.raw bs=4M iflag=fullblock conv=sparse status=none
    echo "$digest  /tmp/pi5.raw" | sha256sum --check -
    python3 ChromaOS/tools/chroma-build.py --vmware /tmp/pi5.raw --device device_samsung/gts7fewifi \
        --allow-device-hooks --out "$release" --mode loopback --size-gb 16
fi
python3 ChromaOS/tools/verify-image.py --release "$release" --kver 7.4.0-gts7fewifi-chromaos \
    --device device_samsung/gts7fewifi --allow-device-hooks
if [[ ! -e /verify-only ]]; then
    cp -r "$release/esp" /output/
    mkdir -p /output/fydeos
    pigz -1 -c "$release/fydeos/fydeos.img" > /output/fydeos/fydeos.img.gz
    cp "$release/SHA256SUMS.txt" /output/SHA256SUMS.raw
fi
