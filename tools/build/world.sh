#!/bin/sh
# Build FreeBSD's userland from freebsd/src for arm64 and install it,
# unprivileged, into $OBJ/world (installworld -DNO_ROOT: owners, modes and
# flags go to $OBJ/world/METALOG). tools/hv/mk-zfs-install-mfs.sh packs it
# for the SSD. Works natively on the Mac or cross on another FreeBSD host;
# a cross build takes a few hours.
set -e
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
. "$ROOT/tools/env.sh"
cd "$SRC"
mk() { env MAKEOBJDIRPREFIX=$OBJ make -j$(sysctl -n hw.ncpu) TARGET=arm64 TARGET_ARCH=aarch64 "$@"; }
T0=$(date +%s)
mk buildworld > $LOGS/buildworld.txt 2>&1 || { tail -30 $LOGS/buildworld.txt; exit 1; }
rm -rf "$OBJ/world"
mkdir -p "$OBJ/world"
mk installworld distribution -DNO_ROOT DESTDIR=$OBJ/world > $LOGS/installworld.txt 2>&1 ||
	{ tail -30 $LOGS/installworld.txt; exit 1; }
echo "== world in $OBJ/world ($(( ($(date +%s) - T0) / 60 )) min)"
