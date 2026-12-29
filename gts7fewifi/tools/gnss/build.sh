#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail
cd "$(dirname "$0")/../../../.."
work=$(mktemp -d "$PWD/artifacts/tmp/gnss.XXXXXXXX")
trap 'rm -rf -- "$work"' EXIT
overlay=$PWD/device_samsung/gts7fewifi/rootfs-overlay/usr
licenses=$overlay/share/licenses/t733-rmtfs
mkdir -p "$work/sys" "$licenses" "$overlay/sbin"
for name in qrtr rmtfs tqftpserv; do
    bash device_samsung/gts7fewifi/tools/fetch-msm.sh "$name" "$work/$name"
    install -m644 "$work/$name/LICENSE" "$licenses/$name.LICENSE"
done
cp device_samsung/gts7fewifi/tools/gnss/firmware.c "$work/"
cd "$work"
# Use the direct sysfs backend. Force a RAM shadow even if invoked without -r.
echo '#include <endian.h>' >sys/endian.h
sed -i 's/bool read_only = false;/bool read_only = true;/' rmtfs/rmtfs.c
grep -Fq 'bool read_only = true;' rmtfs/rmtfs.c
# Upstream re-enters run_rmtfs() on QRTR ENETRESET. Re-publish the service
# but never start MPSS a second time. Keep the state fd for orderly shutdown.
patch --batch -p1 -d rmtfs <"$OLDPWD/device_samsung/gts7fewifi/tools/gnss/rmtfs-once.patch"
"${CROSS_COMPILE:-aarch64-linux-gnu-}gcc" -Os -static -s -fstack-protector-strong -pthread -DANDROID -I. -Iqrtr/include \
    qrtr/lib/{qrtr,qmi,logging}.c rmtfs/{qmi_rmtfs,rmtfs,rproc,sharedmem,storage,util}.c -o t733-rmtfs
# Use the upstream QRTR transport with a board-specific two-file allowlist.
"${CROSS_COMPILE:-aarch64-linux-gnu-}gcc" -Os -static -s -fstack-protector-strong -DANDROID -I. -Iqrtr/include -Itqftpserv \
    qrtr/lib/{qrtr,qmi,logging}.c tqftpserv/tqftpserv.c firmware.c -o t733-tqftpserv
"${CROSS_COMPILE:-aarch64-linux-gnu-}gcc" -Os -static -s -Wall -Wextra -Werror \
    "$OLDPWD/device_samsung/gts7fewifi/tools/gnss/wait-tqftp.c" -o t733-wait-tqftp
install -m755 t733-rmtfs t733-tqftpserv t733-wait-tqftp "$overlay/sbin/"
