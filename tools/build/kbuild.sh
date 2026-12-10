#!/bin/sh
# arm64 kernel build of freebsd/src, natively on the Mac or cross on another
# FreeBSD host (a cross host first needs `make kernel-toolchain` in freebsd/src
# with the same MAKEOBJDIRPREFIX, TARGET and TARGET_ARCH).
# Usage: [KERNCONF=...] [MODULES=1] kbuild.sh [make args]   → $KOBJ/kernel
# GENERIC-MACH (the default) is the M5 kernel: GENERIC, 4 KiB pages, plus the
# Darwin hooks. MODULES=1 also builds sys/modules (zfs, mach, darwin, ...);
# otherwise the build is incremental and kernel-only (KERNFAST skips
# config(8) once the obj directory exists).
set -e
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
. "$ROOT/tools/env.sh"
cd "$SRC"
fast=-DKERNFAST
[ -d "$KOBJ" ] || fast=
mods=NO_MODULES=yes
[ "${MODULES:-0}" = 1 ] && { mods=; fast=; }
T0=$(date +%s)
env MAKEOBJDIRPREFIX=$OBJ make -j$(sysctl -n hw.ncpu) TARGET=arm64 TARGET_ARCH=aarch64 KERNCONF=$KERNCONF \
	buildkernel $fast $mods "$@" > $LOGS/kbuild.txt 2>&1 ||
	{ grep -E 'error|Error' $LOGS/kbuild.txt | head -20; exit 1; }
echo "== kernel built in $(( $(date +%s) - T0 )) s: $KERNEL_FILE"
