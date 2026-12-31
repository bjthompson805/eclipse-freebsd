#!/bin/sh
# Build drm-kmod (freebsd/drm-kmod, 6.12-lts) for arm64 against the kernel
# build (tools/build/kbuild.sh): the display (appledrm, in "apple") and GPU
# (agxdrm, in "agx") drivers and the DRM core they need.
# Usage: [KERNCONF=...] drmkbuild.sh [KMODS]
#   → $DRMOBJ (tools/env.sh)/<path of freebsd/drm-kmod>/<mod>/<mod>.ko
set -e
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
. "$ROOT/tools/env.sh"
. "$ROOT/tools/build/compiler.sh"
check_kernel_clang
KMODS=${1:-dmabuf ttm drm linuxkpi_video apple agx avd}
K=$KOBJ
D=$DRMOBJ
cd "$SRC"
env MAKEOBJDIRPREFIX=$OBJ make TARGET=arm64 TARGET_ARCH=aarch64 buildenv \
	BUILDENV_SHELL="sh -c 'cd $DRM && make -k -j$(sysctl -n hw.ncpu) SYSDIR=$SRC/sys KERNBUILDDIR=$K MAKEOBJDIRPREFIX=$D DEVELOPER=1 KMODS=\"$KMODS\" WITHOUT_DEBUG_FILES=1'" \
	> $LOGS/drmkmod-build.txt 2>&1 ||
	{ grep -E 'error:|\*\*\* \['  $LOGS/drmkmod-build.txt | head -20; exit 1; }
echo "== built: $KMODS"
find "$D" -name '*.ko' | sort
