#!/bin/sh
# Mesa's OpenGL stack (mesa-aurora m5-metal) as Mach-O arm64 for Darwin
# processes on FreeBSD: EGL (Wayland, X11, surfaceless), libGL (GLX dri, for
# the desktop GL entry points Darling's OpenGL.framework re-exports),
# GLESv2 and libgallium with the aurora driver, built for a Darwin host with
# KMS/DRM (-Ddarwin-drm=true: darwin.ko passes the DRM ioctls through).
# Installs into Darling's native stage ($NATIVE_STAGE,
# prefix /usr/lib/native) with absolute install names, where Darling's
# wrap_elf() takes libEGL.dylib and libGL.dylib instead of placeholders.
# Reuses the native build's host tools (mesa_clc, vtn_bindgen2, asahi_clc).
# Needs: $MESA_HOST, its python venv (mako), the stage's Mach-O
# libdrm, wayland, X11/xcb libraries and libxshmfence
# (build-native-libs.sh).
#
# usage: sh mesa-darwin-gl.sh [ninja args]   (build dir: $OBJ/mesa-darwin-gl)
set -e
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
. "$ROOT/tools/env.sh"
N=$MESA_HOST
B=$OBJ/mesa-darwin-gl
STAGE=$NATIVE_STAGE
NATIVE=/usr/lib/native
export PATH=$MESA_VENV/bin:$N/src/compiler/clc:$N/src/compiler/spirv:$N/src/aurora/clc:$PATH
sed -e "s|@STAGE@|$NATIVE_STAGE|g" -e "s|@SDK@|$DARLING_SDK|g" -e "s|@MESA@|$MESA|g" \
    -e "s|@LIBCXX@|$DARLING/src/external/libcxx/include|g" -e "s|@DARLING_ROOT@|$DARLING_ROOT|g" \
    "$ROOT/darwin/metal/mesa-darwin.cross" > "$OBJ/mesa-darwin.cross"
if [ ! -f "$B/build.ninja" ]; then
	env -u PKG_CONFIG_LIBDIR -u PKG_CONFIG_SYSROOT_DIR -u PKG_CONFIG_PATH \
	meson setup "$B" "$MESA" \
	    --cross-file "$OBJ/mesa-darwin.cross" \
	    --prefix=$NATIVE --libdir=. --includedir=include --buildtype=release \
	    -Ddarwin-drm=true -Dgallium-drivers=aurora -Dvulkan-drivers= \
	    -Dplatforms=wayland,x11 -Dglx=dri -Dglx-direct=false -Degl=enabled \
	    -Dgbm=disabled -Dopengl=true -Dgles1=disabled -Dgles2=enabled \
	    -Dglvnd=disabled -Dllvm=disabled -Dmesa-clc=system \
	    -Dprecomp-compiler=system -Dzlib=disabled -Dzstd=disabled \
	    -Dexpat=disabled -Dxmlconfig=disabled -Dshader-cache=disabled \
	    -Dvalgrind=disabled -Dlibunwind=disabled -Dbuild-tests=false -Dtools= \
	    -Dvideo-codecs= -Dgallium-va=disabled -Dwayland-protocols:tests=false
fi
ninja -C "$B" "$@"
DESTDIR=$STAGE meson install -C "$B" --no-rebuild --quiet

# Install names: /usr/lib/native/<file> for Mesa's libraries and their
# references to each other (meson leaves @rpath/<file>); no run paths into
# the stage. As build-native-libs.sh fix_install_names.
for f in "$STAGE$NATIVE"/libEGL.1.dylib "$STAGE$NATIVE"/libGL.1.dylib \
    "$STAGE$NATIVE"/libGLESv2.2.dylib "$STAGE$NATIVE"/libgallium-*.dylib; do
	base=$(basename "$f")
	llvm-install-name-tool19 -id "$NATIVE/$base" "$f"
	llvm-objdump19 --macho --dylibs-used "$f" | awk 'NR > 1 { print $1 }' |
	while read -r dep; do
		case $dep in
		@rpath/*) llvm-install-name-tool19 -change "$dep" "$NATIVE/${dep#@rpath/}" "$f" ;;
		esac
	done
	llvm-objdump19 --macho --rpaths "$f" | awk 'NR > 1 { print $1 }' |
	while read -r rp; do
		case $rp in
		"$OBJ"/*|"$ROOT"/*) llvm-install-name-tool19 -delete_rpath "$rp" "$f" ;;
		esac
	done
done
# The stage's .pc copies with paths into the stage, which Darling's CMake
# reads (as build-native-libs.sh makes them), for Mesa's packages.
for pc in egl gl glesv2 dri; do
	[ -f "$STAGE$NATIVE/pkgconfig/$pc.pc" ] || continue
	sed "s|$NATIVE|$STAGE$NATIVE|g" "$STAGE$NATIVE/pkgconfig/$pc.pc" > "$STAGE/pkgconfig/$pc.pc"
done
echo "==> installed in $STAGE$NATIVE"
ls -l "$STAGE$NATIVE"/libEGL* "$STAGE$NATIVE"/libGL* "$STAGE$NATIVE"/libgallium-*
