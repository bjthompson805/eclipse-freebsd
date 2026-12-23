#!/bin/sh
# Install the kernel, its modules and the drm-kmod modules built by
# kbuild.sh (MODULES=1) and drmkbuild.sh. Run as root, on the Mac or with
# DESTDIR pointing at the mounted pool.
#
# Usage: [DESTDIR=/mnt] [INSTKERNNAME=kernel.test] install-kernel.sh
#   INSTKERNNAME installs into /boot/$INSTKERNNAME instead of /boot/kernel,
#   with drm-kmod's modules next to the kernel, so a test kernel can be
#   picked at the loader prompt or with nextboot(8) and the running one
#   stays untouched. The default replaces /boot/kernel (the old one becomes
#   /boot/kernel.old) and puts drm-kmod's modules in /boot/modules.
set -e
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
. "$ROOT/tools/env.sh"
DESTDIR=${DESTDIR:-}
name=${INSTKERNNAME:-kernel}
cd "$SRC"
env MAKEOBJDIRPREFIX=$OBJ make TARGET=arm64 TARGET_ARCH=aarch64 KERNCONF=$KERNCONF \
	installkernel INSTKERNNAME=$name DESTDIR=$DESTDIR > $LOGS/installkernel.txt 2>&1 ||
	{ tail -20 $LOGS/installkernel.txt; exit 1; }
if [ "$name" = kernel ]; then moddir=$DESTDIR/boot/modules; else moddir=$DESTDIR/boot/$name; fi
mkdir -p "$moddir"
find "$OBJ/drm-kmod" -name '*.ko' -exec install -m 555 {} "$moddir/" \;
kldxref "$moddir" 2>/dev/null || :
echo "== installed $DESTDIR/boot/$name (drm-kmod modules in $moddir)"
