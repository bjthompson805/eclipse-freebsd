#!/bin/sh
# Configure (when the build dir is missing) and build Mesa's Metal-on-AGX
# tools (mesa-aurora m5-metal, -Dasahi-metal=true) as Mach-O arm64 for
# Darwin processes on FreeBSD, reusing the native build's host tools
# (mesa_clc, vtn_bindgen2, asahi_clc) so the cross build needs no LLVM.
# Needs: the native build $MESA_HOST (graphics/build-mesa.sh host), its
# python venv (mako), and the Mach-O libdrm from Darling's
# build-native-libs.sh. Also builds indium_agx (libindium_agx.dylib, install
# name /usr/lib/native/libindium_agx.dylib) and indium_test, with the
# Indium headers from Darling's tree.
#
# usage: mesa-darwin.sh [ninja args]   (build dir: $OBJ/mesa-darwin)
set -e
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
. "$ROOT/tools/env.sh"
N=$MESA_HOST
B=$OBJ/mesa-darwin
INDIUM=$DARLING/src/external/metal/deps/indium/include
export PATH=$MESA_VENV/bin:$N/src/compiler/clc:$N/src/compiler/spirv:$N/src/aurora/clc:$PATH
sed -e "s|@STAGE@|$NATIVE_STAGE|g" -e "s|@SDK@|$DARLING_SDK|g" -e "s|@MESA@|$MESA|g" \
    -e "s|@LIBCXX@|$DARLING/src/external/libcxx/include|g" -e "s|@DARLING_ROOT@|$DARLING_ROOT|g" \
    "$ROOT/darwin/metal/mesa-darwin.cross" > "$OBJ/mesa-darwin.cross"
if [ ! -f "$B/build.ninja" ]; then
	env -u PKG_CONFIG_LIBDIR -u PKG_CONFIG_SYSROOT_DIR -u PKG_CONFIG_PATH \
	meson setup "$B" "$MESA" \
	    --cross-file "$OBJ/mesa-darwin.cross" \
	    -Dasahi-metal=true -Dvulkan-drivers= -Dgallium-drivers= -Dtools= \
	    -Dplatforms= -Dglx=disabled -Degl=disabled -Dgbm=disabled \
	    -Dopengl=false -Dgles1=disabled -Dgles2=disabled -Dllvm=disabled \
	    -Dmesa-clc=system -Dprecomp-compiler=system \
	    -Dzlib=disabled -Dzstd=disabled -Dexpat=disabled -Dxmlconfig=disabled \
	    -Dshader-cache=disabled -Dvalgrind=disabled -Dlibunwind=disabled \
	    -Dbuild-tests=false -Dindium-include-dir="$INDIUM"
fi
ninja -C "$B" "$@" src/aurora/metal/air_agx src/aurora/metal/metal_run src/aurora/metal/metal_draw \
    src/aurora/metal/indium/libindium_agx.dylib src/aurora/metal/indium/indium_test
