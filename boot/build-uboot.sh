#!/bin/sh
# Build Asahi U-Boot on FreeBSD with base clang/lld + GNU dtc.
# Usage: build-uboot.sh [normal|crumbs] [make args...]
#   normal → $OBJ/u-boot-normal/u-boot-nodtb.bin
#   crumbs → $OBJ/u-boot-crumbs/u-boot-nodtb.bin (watchdog breadcrumbs, no WDT autostart)
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd)
. "$ROOT/tools/env.sh"
variant=${1:-normal}
[ $# -gt 0 ] && shift
cd "$UBOOT"
export PATH=$TOOLCHAIN_BIN:$PATH
O=$OBJ/u-boot-$variant
# The build starts from boot/u-boot-m5.config whenever that file changes, not
# only the first time: a config edited in $O alone never reaches the repository
# (a boot object once went out without blkmap that way).
if ! cmp -s "$ROOT/boot/u-boot-m5.config" $O/.config.m5; then
	mkdir -p $O
	cp "$ROOT/boot/u-boot-m5.config" $O/.config
	[ $variant = crumbs ] && scripts/config --file $O/.config -d WATCHDOG_AUTOSTART
	cp "$ROOT/boot/u-boot-m5.config" $O/.config.m5
fi
extra=-mstrict-align
[ $variant = crumbs ] && extra="$extra -DAPPLE_CRUMBS"
gmake -j"$(sysctl -n hw.ncpu)" O=$O CC="clang --target=aarch64-none-elf -isystem $TOOLCHAIN_INCLUDE" \
    LD=ld.lld OBJCOPY=llvm-objcopy AR=llvm-ar NM=llvm-nm STRIP=llvm-strip \
    CROSS_COMPILE=aarch64-none-elf- DTC=/usr/local/bin/dtc KCFLAGS="$extra" "$@"
ls -la $O/u-boot-nodtb.bin
