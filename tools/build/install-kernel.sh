#!/bin/sh
# Install the kernel, its modules and the drm-kmod modules built by
# kbuild.sh (MODULES=1) and drmkbuild.sh. Run as root, on the Mac or with
# DESTDIR pointing at the mounted pool.
#
# Usage: [DESTDIR=/mnt] [INSTKERNNAME=kernel.test] install-kernel.sh
#   The kernel goes into /boot/kernel.N, N one more than the highest there,
#   and becomes the one that starts (/boot/loader.conf.d/kernel.conf). No
#   other kernel is touched: /boot/kernel is the eclipse-kernel package's.
#   The loader's menu starts any of them. To go back to the package's:
#   rm /boot/loader.conf.d/kernel.conf
#
#   INSTKERNNAME installs into /boot/$INSTKERNNAME instead and leaves the
#   default as it is, so that a test kernel can be picked in the loader's
#   menu or with nextboot(8).
#
# drm-kmod's modules go next to the kernel they were built for.
set -e
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
. "$ROOT/tools/env.sh"
. "$ROOT/tools/build/compiler.sh"
check_kernel_clang
DESTDIR=${DESTDIR:-}
name=${INSTKERNNAME:-}
if [ -z "$name" ]; then
	last=0
	for d in "$DESTDIR"/boot/kernel.[0-9]*; do
		n=${d##*/kernel.}
		case $n in
		*[!0-9]*) continue ;;
		esac
		if [ "$n" -gt "$last" ]; then
			last=$n
		fi
	done
	name=kernel.$((last + 1))
fi
cd "$SRC"
env MAKEOBJDIRPREFIX=$OBJ make TARGET=arm64 TARGET_ARCH=aarch64 KERNCONF=$KERNCONF \
	installkernel INSTKERNNAME=$name DESTDIR=$DESTDIR > $LOGS/installkernel.txt 2>&1 ||
	{ tail -20 $LOGS/installkernel.txt; exit 1; }
moddir=$DESTDIR/boot/$name
find "$OBJ/drm-kmod" -name '*.ko' -exec install -m 555 {} "$moddir/" \;
kldxref "$moddir" 2>/dev/null || :
for f in kernel linker.hints dmabuf.ko drm.ko appledrm.ko agxdrm.ko; do
	[ -s "$moddir/$f" ] || { echo "$moddir/$f is missing: the default kernel is unchanged" >&2; exit 1; }
done
echo "== installed $moddir"
if [ -z "${INSTKERNNAME:-}" ]; then
	mkdir -p "$DESTDIR/boot/loader.conf.d"
	conf=$DESTDIR/boot/loader.conf.d/kernel.conf
	printf '# The kernel that starts (tools/build/install-kernel.sh).\nkernel="%s"\n' "$name" > "$conf.new"
	mv "$conf.new" "$conf"
	echo "== $name starts from now on ($conf)"
fi
