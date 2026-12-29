#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Diagnostic tool only. Use a local checkout of Cisco OpenH264 at Chromium
# 150.0.7871.208's DEPS revision 652bdb7719f30b52b08e506645a7322ff1b2cc6f.
set -euo pipefail
src=$(cd "$(dirname "$0")" && pwd)
codec=${1:?OpenH264 source}
out=${2:?output binary}
cc=${CROSS_COMPILE:-aarch64-linux-gnu-}
opts=()
if [[ ! -e $codec/.git ]]; then
    # Release tarballs do not have the history expected by generate_version.sh.
    version=$codec/codec/common/inc/version_gen.h
    if [[ ! -e $version ]]; then
        sed 's/\$FULL_VERSION/""/' "$version.template" >"$version"
    fi
    opts+=(-o generate-version)
fi
make -C "$codec" "${opts[@]}" -j6 OS=linux ARCH=arm64 CC="${cc}gcc" CXX="${cc}g++" \
    AR="${cc}ar" AS="${cc}gcc" libopenh264.a
"${cc}gcc" -static -Wall -Wextra -Werror -O2 -s -isystem "$codec/codec/api" \
    "$src/probe-codec.c" "$codec/libopenh264.a" -lstdc++ -pthread -lm -o "$out"
