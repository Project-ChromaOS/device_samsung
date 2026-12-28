#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Build AIDL v2 against the installed FydeOS Android 13 ABI, not the NDK stub.
set -euo pipefail
dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
root=$(cd "$dir/../../../.." && pwd)
target=$(realpath -m "${1:?output directory}")
image=$(realpath "${2:-$root/artifacts/tmp/root-pi5/opt/google/containers/android/system.raw.img}")
cache=$(realpath -m "${ARC_GNSS_CACHE:-$root/toolchains/gnss/arc-13}")
ndk=${ANDROID_NDK_HOME:-/opt/android-ndk}/toolchains/llvm/prebuilt/linux-x86_64/bin
sq=${UNSQUASHFS:-$root/toolchains/squash/usr/bin/unsquashfs}
[[ -x $sq ]] || sq=unsquashfs
[[ -x $ndk/aarch64-linux-android33-clang++ ]]
echo "827d520ac4087e4f63e09f41217b3c9a05b16f1f1738080db1da6a5f6878c2dd  $image" | sha256sum -c -
mkdir -p "$root/artifacts/tmp" "$cache"
work=$(mktemp -d "$root/artifacts/tmp/arc-gnss.XXXXXXXX")
trap 'rm -rf -- "$work"' EXIT

revision=refs/tags/android-13.0.0_r1
gitiles=https://android.googlesource.com/platform
while read -r sum file; do
    if [[ ! -f $cache/$file ]]; then
        case $file in
            bin/aidl|lib64/libc++.so)
                curl -fLsS --retry 2 --max-time 30 \
                    "$gitiles/prebuilts/build-tools/+/$revision/linux-x86/$file?format=TEXT" |
                    base64 -d >"$work/data" ;;
            *) exit 2 ;;
        esac
        printf '%s  %s\n' "$sum" "$work/data" | sha256sum --strict --quiet -c -
        install -Dm644 "$work/data" "$cache/$file"
    fi
done <"$dir/arc-inputs.sha256"
(cd "$cache" && sha256sum --strict --quiet -c "$dir/arc-inputs.sha256")
chmod 0755 "$cache/bin/aidl"

mkdir -p "$work"/{aidl,source,include,obj}
source_dir=$dir/../../third_party/android-13
cp -a "$source_dir/gnss-aidl-v2/." "$work/aidl/"
[[ $(<"$work/aidl/.hash") == fc957f1d3d261d065ff5e5415f2d21caa79c310f ]]
mapfile -t interfaces < <(find "$work/aidl" -name '*.aidl' -type f | LC_ALL=C sort)
"$cache/bin/aidl" --lang=ndk --structured --stability=vintf --min_sdk_version=33 --version=2 \
    --hash="$(<"$work/aidl/.hash")" -I "$work/aidl" -o "$work/source" -h "$work/include" "${interfaces[@]}"
"$sq" -processors 2 -no-progress -no-xattrs -d "$work/system" "$image" system/lib64/libbinder_ndk.so
compiler=$ndk/aarch64-linux-android33-clang++
flags=(-std=c++17 -Os -DNDEBUG -DBINDER_STABILITY_SUPPORT -D__ANDROID_VENDOR__
       -ffunction-sections -fdata-sections -isystem "$work/include" -isystem "$source_dir/include")
find "$work/source" -name '*.cpp' -type f -print0 | xargs -0 -n 1 -P 3 \
    bash -c 'set -eu; output=$1; shift; last="${@: -1}"; exec "${@}" -c -o "$output/$(basename "$last" .cpp).o"' \
    _ "$work/obj" "$compiler" "${flags[@]}"
"$compiler" "${flags[@]}" -Wall -Wextra -Werror -c "$dir/arc.cpp" -o "$work/obj/service.o"

link=(-pthread -static-libstdc++ -Wl,--gc-sections,--no-undefined,--allow-shlib-undefined,-z,relro,-z,now -s)
lib="$work/system/system/lib64/libbinder_ndk.so"
"$compiler" "${link[@]}" "$work"/obj/*.o "$lib" -o "$work/service"
mkdir -p "$target"
install -m0755 "$work/service" "$target/android.hardware.gnss-service.example"
sha256sum "$target/android.hardware.gnss-service.example"

if [[ -n ${ARC_GNSS_TEST:-} ]]; then
    rm "$work/obj/service.o"
    "$compiler" "${flags[@]}" -Wall -Wextra -Werror -c "$ARC_GNSS_TEST" -o "$work/obj/check.o"
    "$compiler" "${link[@]}" "$work"/obj/*.o "$lib" -o "$work/check"
    install -m0755 "$work/check" "$target/arc-gnss-test"
fi
