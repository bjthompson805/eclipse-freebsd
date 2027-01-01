#!/bin/sh
# Builds the native FreeBSD tests of darwin-display-host's display path (not Darwin
# programs, unlike build.sh's), against the host's Mesa, libdrm and
# libwayland-client, and agxdrm's uapi header from the Mesa tree:
#   importtest   the host's EGL imports darwin-display-host's kind of dma-buf
#   displaytest  pvgpudisplay.c's window, without the Apple jail
# The protocols' code is generated into obj/pvgpu-native.
set -e
cd "$(dirname "$0")"
ROOT=$(cd ../.. && pwd)
GEN=$ROOT/obj/pvgpu-native
WP=/usr/local/share/wayland-protocols
CFLAGS="-O1 -Wall -I/usr/local/include -I/usr/local/include/libdrm
    -I$ROOT/graphics/mesa/include/drm-uapi"

cc $CFLAGS importtest.c -o importtest \
    -L/usr/local/lib -lEGL -lGLESv2 -lgbm -ldrm

mkdir -p $GEN
for x in stable/xdg-shell/xdg-shell stable/viewporter/viewporter \
    stable/linux-dmabuf/linux-dmabuf-v1; do
	n=$(basename $x)
	wayland-scanner client-header $WP/$x.xml $GEN/$n-client-protocol.h
	wayland-scanner private-code $WP/$x.xml $GEN/$n-protocol.c
done
cc $CFLAGS -I$GEN displaytest.c pvgpudisplay.c $GEN/xdg-shell-protocol.c \
    $GEN/viewporter-protocol.c $GEN/linux-dmabuf-v1-protocol.c \
    -o displaytest -L/usr/local/lib -lwayland-client -ldrm -lpthread
