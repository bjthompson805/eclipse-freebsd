#!/bin/sh
# Build Aurora Silicon's libva-v4l2_request (GPL-3.0), with which VA-API
# programs use the video decoder, into $OBJ/libva-driver, to try a change to
# it or to the kernel's V4L2 headers. Systems have the package of
# freebsd/ports/multimedia/libva-v4l2_request, whose commit, patch and
# headers this takes.
# Needs git, meson, ninja, pkgconf, libva and libdrm.
#
# To use it:
#   LIBVA_DRIVERS_PATH=$OBJ/libva-driver LIBVA_DRIVER_NAME=v4l2_request ffmpeg \
#       -hwaccel vaapi -hwaccel_device /dev/dri/renderD128 ...
set -e
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
. "$ROOT/tools/env.sh"
port=$ROOT/freebsd/ports/multimedia/libva-v4l2_request
url=https://github.com/aurora-silicon/libva-v4l2_request.git
commit=$(sed -n 's/^GH_TAGNAME=[[:space:]]*//p' "$port/Makefile")
w=$OBJ/libva-driver/src

if [ "$(git -C "$w" rev-parse HEAD 2> /dev/null)" != "$commit" ]; then
	rm -rf "$w"
	mkdir -p "$w"
	git -C "$w" init -q
	git -C "$w" fetch -q --depth 1 "$url" "$commit"
	git -C "$w" checkout -q FETCH_HEAD
	patch -s -d "$w" -p0 < "$port/files/patch-src_driver.c"
fi

rm -rf "$w/build"
CFLAGS="-I$port/files/include -idirafter $SRC/sys -DENODATA=ENOATTR" \
    meson setup "$w/build" "$w" -Dbuildtype=release \
    > "$LOGS/vadriver.txt" 2>&1 &&
    ninja -C "$w/build" src/v4l2_request_drv_video.so \
    >> "$LOGS/vadriver.txt" 2>&1 || { tail -20 "$LOGS/vadriver.txt"; exit 1; }
cp "$w/build/src/v4l2_request_drv_video.so" "$OBJ/libva-driver/"
echo "== $OBJ/libva-driver/v4l2_request_drv_video.so"
