#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Prepare headers and link inputs for FydeOS 23.1 ARM64. No host installation.
set -euo pipefail
cd "$(dirname "$0")/../../../.."
root=$PWD
dir=toolchains/t733-camera
mkdir -p "$dir"/{include/cros-camera,include/jpeg,lib,build}
cd "$dir"
vendor=$root/device_samsung/gts7fewifi/third_party
mkdir -p libcamera-0.3.0/include
cp -a "$vendor/libcamera/include/android" libcamera-0.3.0/include/
cp "$vendor"/libjpeg-turbo/{jpeglib.h,jmorecfg.h,jerror.h} include/jpeg/
cp "$vendor"/platform2/cros-camera/*.h include/cros-camera/
# The Pi 5 base provides libjpeg-turbo 3.0.0 with the JPEG 6b ABI.
printf '%s\n' '#define JPEG_LIB_VERSION 62' '#define LIBJPEG_TURBO_VERSION_NUMBER 3000000' \
    '#define BITS_IN_JSAMPLE 8' '#define MEM_SRCDST_SUPPORTED 1' >include/jpeg/jconfig.h

link_input() {
    local hash=$1 file=$2
    if [[ ! -s lib/$file ]]; then
        debugfs -R "dump /usr/lib64/$file lib/$file.tmp" "$root/artifacts/tmp/pi5.raw?offset=3068133376"
        echo "$hash  lib/$file.tmp" | sha256sum -c -
        mv "lib/$file.tmp" "lib/$file"
    fi
    echo "$hash  lib/$file" | sha256sum -c -
}
link_input 34bdb5cea5c45831a9ecbc86db39e435a27d35ef63b6f0fe889f349ed813bdb5 libjpeg.so.62.4.0
link_input f32291c805a8ddeeb2b5ff6db5435044d5cf165d7a4cbaf77ee9f0d9dbcae3a0 libcros_camera.so
link_input 3af535d30ac6509c6a5062a0844389bc7b51070a19185585b97622cdcd1dde26 libcros_camera_android_deps.so
