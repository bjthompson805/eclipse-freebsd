#!/bin/sh
# Builds drmtest: the DRM uapi headers from mesa-aurora, the Mach-O libdrm
# from Darling's build-native-libs.sh (stage headers, /compat/darwin library).
cd "$(dirname "$0")"
ROOT=$(cd ../.. && pwd)
. "$ROOT/tools/env.sh"
STAGE=$NATIVE_STAGE/usr/lib/native
DARWIN_CFLAGS="-I$MESA/include/drm-uapi -I$STAGE/include -I$STAGE/include/libdrm" \
DARWIN_LDFLAGS="-L/compat/darwin/usr/lib/native -ldrm" \
    exec sh semtest.sh drmtest
