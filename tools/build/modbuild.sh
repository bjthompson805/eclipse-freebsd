#!/bin/sh
# Build kernel modules from freebsd/src/sys/modules against the kernel build
# (tools/build/kbuild.sh), for kldload tests on the Mac without a reboot.
# Usage: modbuild.sh MOD...   → $OBJ/kmod-$KERNCONF/<mod>/<mod>.ko
set -e
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
. "$ROOT/tools/env.sh"
. "$ROOT/tools/build/compiler.sh"
check_kernel_clang
K=$KOBJ
D=$OBJ/kmod-$KERNCONF
LOG=$LOGS/modbuild.txt
: > $LOG
cd "$SRC"
for m in "$@"; do
	mkdir -p $D/$m
	env MAKEOBJDIRPREFIX=$OBJ make TARGET=arm64 TARGET_ARCH=aarch64 buildenv \
		BUILDENV_SHELL="sh -c 'cd sys/modules/$m && make -j20 KERNBUILDDIR=$K MAKEOBJDIR=$D/$m WITHOUT_DEBUG_FILES=1 obj all'" \
		>> $LOG 2>&1 || { grep -E 'error:|\*\*\* \[' $LOG | head -20; exit 1; }
	ls -l $D/$m/$m.ko
done
