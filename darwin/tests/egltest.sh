#!/bin/sh
# Builds egltest: Mesa's EGL/GL headers and Mach-O libraries from the native
# stage (darwin/metal/mesa-darwin-gl.sh), linked by their real
# files: the unversioned names in /compat/darling are Darling's wrappers.
cd "$(dirname "$0")"
ROOT=$(cd ../.. && pwd)
. "$ROOT/tools/env.sh"
STAGE=$NATIVE_STAGE/usr/lib/native
DARWIN_CFLAGS="-I$STAGE/include" \
DARWIN_LDFLAGS="$STAGE/libEGL.1.dylib $STAGE/libGL.1.dylib $STAGE/libwayland-client.0.dylib" \
    exec sh semtest.sh egltest
