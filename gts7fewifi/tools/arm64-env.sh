#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Source from Bash to select the local bindgen and matching Rust sources.
t733_workspace=$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)
export TMPDIR="$t733_workspace/artifacts/tmp"
mkdir -p "$TMPDIR"
export ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- LOCALVERSION=
export PATH="$t733_workspace/toolchains/rust-arm64/usr/bin:$PATH"
export RUST_LIB_SRC="$t733_workspace/toolchains/rust-arm64/rust-src-1.100.1/rust-src/lib/rustlib/src/rust/library"
unset t733_workspace
