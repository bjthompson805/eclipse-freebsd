#!/bin/sh
# Build the video decoder's firmware (video/avd-fw, Aurora Silicon's open one)
# for the M5, "v5 tier 2", into $OBJ/avd-fw/avd-fw-v5-t2.bin, and run its
# queue test.
# Usage: build-avdfw.sh [install]
#   install (as root)  also into /boot/firmware/apple, where apple_avd looks
#
# It is for a Cortex-M3 with no operating system: LLVM 19's clang (the llvm19
# package, which the kernel is built with too) has the headers it needs, the
# base system's hasn't. Its Makefile is GNU make's.
set -e
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
. "$ROOT/tools/env.sh"
name=avd-fw-v5-t2.bin
out=$OBJ/avd-fw
if [ "${1:-}" != install ] || [ ! -f "$out/$name" ]; then
	rm -rf "$out"
	mkdir -p "$out/src"
	cp -R "$ROOT/video/avd-fw/" "$out/src/"
	gmake -s -C "$out/src" AVD_VER=5 AVD_TIER=2 \
	    CC="/usr/local/bin/clang19 -ffreestanding" \
	    OBJCOPY=/usr/local/bin/llvm-objcopy19
	gmake -s -C "$out/src" test HOSTCC=/usr/bin/cc
	cp "$out/src/build/$name" "$out/$name"
	echo "== $out/$name"
fi
if [ "${1:-}" = install ]; then
	install -d -m 755 "${DESTDIR:-}/boot/firmware/apple"
	install -m 444 "$out/$name" "${DESTDIR:-}/boot/firmware/apple/$name"
	echo "== ${DESTDIR:-}/boot/firmware/apple/$name"
fi
