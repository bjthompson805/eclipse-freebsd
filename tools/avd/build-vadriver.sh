#!/bin/sh
# Build Aurora Silicon's libva-v4l2_request (GPL-3.0), with which VA-API
# programs use the video decoder, into $OBJ/libva-driver. Until there is a
# port of it: fetched from GitHub at the commit it was tested at, with
# libva-v4l2_request-freebsd.patch, and Linux's V4L2 headers as the kernel
# here has them (sys/arm64/apple/v4l2).
# Needs git, meson, ninja, pkgconf, libva and libdrm.
#
# To use it:
#   LIBVA_DRIVERS_PATH=$OBJ/libva-driver LIBVA_DRIVER_NAME=v4l2_request ffmpeg \
#       -hwaccel vaapi -hwaccel_device /dev/dri/renderD128 ...
set -e
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
. "$ROOT/tools/env.sh"
url=https://github.com/aurora-silicon/libva-v4l2_request.git
commit=d98f11e896eafda4c8decdaec0a5a4f8226050f7
w=$OBJ/libva-driver/src
inc=$OBJ/libva-driver/include

if [ "$(git -C "$w" rev-parse HEAD 2> /dev/null)" != $commit ]; then
	rm -rf "$w"
	mkdir -p "$w"
	git -C "$w" init -q
	git -C "$w" fetch -q --depth 1 $url $commit
	git -C "$w" checkout -q FETCH_HEAD
	patch -s -d "$w" -p1 < "$ROOT/tools/avd/libva-v4l2_request-freebsd.patch"
fi

# <linux/...>: the kernel's copies under their usual names
rm -rf "$inc"
mkdir -p "$inc/linux" "$inc/sys"
for h in videodev2 v4l2-controls v4l2-common media; do
	echo "#include <arm64/apple/v4l2/$h.h>" > "$inc/linux/$h.h"
done
echo "#include <arm64/apple/v4l2/linux_types.h>" > "$inc/linux/types.h"
echo "#include <sys/types.h>" > "$inc/sys/sysmacros.h"
cat > "$inc/linux/dma-buf.h" << 'EOF'
/* What the driver uses of it. */
#pragma once
#include <sys/ioccom.h>
#include <stdint.h>
struct dma_buf_sync { uint64_t flags; };
struct dma_buf_export_sync_file { uint32_t flags; int32_t fd; };
#define DMA_BUF_SYNC_READ	(1 << 0)
#define DMA_BUF_SYNC_WRITE	(2 << 0)
#define DMA_BUF_SYNC_RW		(DMA_BUF_SYNC_READ | DMA_BUF_SYNC_WRITE)
#define DMA_BUF_SYNC_START	(0 << 2)
#define DMA_BUF_SYNC_END	(1 << 2)
#define DMA_BUF_IOCTL_SYNC	_IOW('b', 0, struct dma_buf_sync)
#define DMA_BUF_IOCTL_EXPORT_SYNC_FILE \
	_IOWR('b', 2, struct dma_buf_export_sync_file)
EOF

rm -rf "$w/build"
CFLAGS="-I$inc -idirafter $SRC/sys -DENODATA=ENOATTR" \
    meson setup "$w/build" "$w" -Dbuildtype=release \
    > "$LOGS/vadriver.txt" 2>&1 &&
    ninja -C "$w/build" src/v4l2_request_drv_video.so \
    >> "$LOGS/vadriver.txt" 2>&1 || { tail -20 "$LOGS/vadriver.txt"; exit 1; }
cp "$w/build/src/v4l2_request_drv_video.so" "$OBJ/libva-driver/"
echo "== $OBJ/libva-driver/v4l2_request_drv_video.so"
