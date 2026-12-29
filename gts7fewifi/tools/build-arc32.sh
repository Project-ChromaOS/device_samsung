#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Build 32-bit Mesa drivers for ARC using the target image's libdrm ABI.
set -euo pipefail
cd "$(dirname "$0")/../../.."
device=$PWD/device_samsung/gts7fewifi
export TMPDIR=$PWD/artifacts/tmp
image=${ANDROID_SYSTEM_IMAGE:-$TMPDIR/root-pi5/opt/google/containers/android/system.raw.img}
unsquash=${UNSQUASHFS:-$PWD/toolchains/squash/usr/bin/unsquashfs}
base=$PWD/toolchains/arc-graphics
native=$base/build-env/bin
export PATH=$native:$PATH
sdk=${ANDROID_NDK_HOME:-/opt/android-ndk}/toolchains/llvm/prebuilt/linux-x86_64
# Fetch once, verify on every use, and never extract over a previous build.
cache=${T733_ARC_CACHE:-$base/cache}
mkdir -p "$cache" "$TMPDIR"
work=$(mktemp -d "$TMPDIR/arc32.XXXXXXXX")
trap 'rm -rf -- "$work"' EXIT
source_archive() {
    local url=$1 digest=$2 archive=$cache/${1##*/}
    if [[ ! -f $archive ]]; then
        if [[ ${T733_OFFLINE:-0} == 1 ]]; then
            echo "Missing ARC archive $archive" >&2
            exit 1
        fi
        curl --fail --location --silent --show-error --retry 3 --proto '=https' \
            --output "$work/download" "$url"
        echo "$digest  $work/download" | sha256sum --strict -c -
        mv "$work/download" "$archive"
    fi
    echo "$digest  $archive" | sha256sum --strict -c -
    if (( ! fetch_only )); then
        tar -xJf "$archive" --no-same-owner -C "$work"
    fi
}
fetch_only=0
case "$#:${1:-}" in
    0:) ;;
    1:--fetch-only) fetch_only=1 ;;
    *) echo 'Usage: build-arc32.sh [--fetch-only]' >&2; exit 2 ;;
esac
source_archive https://archive.mesa3d.org/mesa-26.2.5.tar.xz \
    794b3d1729075dae7ebd47c7283b7ca0cdb5dec668f7f11cc0a5d82f6138a0a5
source_archive https://dri.freedesktop.org/libdrm/libdrm-2.4.134.tar.xz \
    ac5e74d157830eb8bee44c6a6bf3ad49774ef0dd2a72bdad74a8f20308b52a95
if (( fetch_only )); then exit 0; fi
base=$work
dest=$base/sysroot/armhf
cd "$base"
mkdir -p "$dest"/{include/libdrm,lib/pkgconfig}
cp "$base"/libdrm-2.4.134/{libsync.h,xf86drm.h,xf86drmMode.h} "$dest/include/"
cp "$base"/libdrm-2.4.134/include/drm/*.h "$dest/include/libdrm/"
"$unsquash" -cat "$image" system/lib/libdrm.so > "$dest/lib/libdrm.so"
# Keep the runtime library supplied by FydeOS. It is only used for linking.
echo "ea338a4fd6895915036ec7b0835e849691ec778c6734eaa9b0e6162cd320b8b9  $dest/lib/libdrm.so" | sha256sum -c -
cat >"$dest/lib/pkgconfig/libdrm.pc" <<PC
Name: libdrm
Description: FydeOS Android runtime libdrm with upstream 2.4.134 headers
Version: 2.4.134
Libs: -L$dest/lib -ldrm
Cflags: -I$dest/include -I$dest/include/libdrm
PC
cat >"$base/armhf.ini" <<CROSS
[binaries]
c = '$sdk/bin/armv7a-linux-androideabi33-clang'
cpp = ['$sdk/bin/armv7a-linux-androideabi33-clang++', '-fno-exceptions', '--start-no-unused-arguments', '-static-libstdc++', '--end-no-unused-arguments']
ar = '$sdk/bin/llvm-ar'
strip = '$sdk/bin/llvm-strip'
pkg-config = 'pkg-config'
[properties]
needs_exe_wrapper = true
pkg_config_libdir = '$dest/lib/pkgconfig'
[host_machine]
system = 'android'
cpu_family = 'arm'
cpu = 'armv7-a'
endian = 'little'
CROSS
meson setup "$base/build/armhf" "$base/mesa-26.2.5" --cross-file "$base/armhf.ini" \
  --buildtype=release --wrap-mode=nodownload --prefix=/vendor --libdir=lib \
  -Dplatforms=android -Dplatform-sdk-version=33 -Dandroid-stub=true -Dandroid-libbacktrace=disabled \
  -Dgallium-drivers=freedreno -Dvulkan-drivers=freedreno -Dfreedreno-kmds=msm -Dllvm=disabled \
  -Dglx=disabled -Degl=enabled -Dgles1=enabled -Dgles2=enabled -Dopengl=false \
  -Degl-lib-suffix=_mesa -Dgles-lib-suffix=_mesa -Dgbm=disabled -Dshared-glapi=enabled \
  -Dxmlconfig=disabled -Dexpat=disabled -Dzstd=disabled -Dvideo-codecs= -Dbuild-tests=false \
  -Dgallium-va=disabled -Dglvnd=disabled -Dandroid-libperfetto=disabled

ninja -C "$base/build/armhf" -j "${JOBS:-3}"
DESTDIR="$base/build/armhf-install" meson install --no-rebuild --strip -C "$base/build/armhf"
cd "$base/build/armhf-install/vendor/lib"
files=(libEGL_mesa.so libGLESv1_CM_mesa.so libGLESv2_mesa.so libgallium_dri.so libvulkan_freedreno.so)
for f in "${files[@]}"; do
    [[ -f $f && ! -L $f ]]
    if readelf -d "$f" | grep -E 'RPATH|RUNPATH|android_stub'; then
        echo "Unexpected search path in $f" >&2
        exit 1
    fi
done
mkdir -p "$device/arc32"
install -m 0644 "${files[@]}" "$device/arc32/"
(cd "$device/arc32" && sha256sum "${files[@]}" >SHA256SUMS && sha256sum -c SHA256SUMS)
