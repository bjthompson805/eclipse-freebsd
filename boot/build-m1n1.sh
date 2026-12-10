#!/bin/sh
# Build m1n1 (boot/m1n1) on FreeBSD with base clang/lld + rustup.
# Output: boot/m1n1/build/m1n1.bin. Extra arguments go to gmake.
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd)
. "$ROOT/tools/env.sh"
cd "$M1N1"
PATH=$HOME/.cargo/bin:$TOOLCHAIN_BIN:$PATH gmake -j"$(sysctl -n hw.ncpu)" USE_CLANG=1 ARCH=aarch64-none-elf TOOLCHAIN= RELEASE=1 \
    EXTRA_CFLAGS="-isystem $TOOLCHAIN_INCLUDE" "$@"
ls -la build/m1n1.bin
