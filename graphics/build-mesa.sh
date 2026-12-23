#!/bin/sh
# Build Mesa (graphics/mesa) natively on the Mac.
#
#   build-mesa.sh host     Honeykrisp (Vulkan) plus the build-time tools
#                          (mesa_clc, vtn_bindgen2, asahi_clc, air2nir,
#                          air_agx) into $MESA_HOST. The Darwin cross builds
#                          (darwin/metal/mesa-darwin*.sh) run these tools,
#                          so they need no LLVM of their own.
#   build-mesa.sh system   The desktop's Mesa: Honeykrisp and the asahi
#                          Gallium driver (OpenGL, GLES, EGL, GBM) for
#                          Wayland and X11, into $OBJ/mesa-system, staged in
#                          $OBJ/mesa-system-dest/usr/local. Install it over
#                          the packages with install-mesa.sh.
#
# Both use $MESA_VENV (Python with mako, PyYAML and packaging) and LLVM 19
# with SPIRV-LLVM-Translator and libclc from packages
# (tools/setup-host.sh). build-compat/freebsd_ioc.h supplies the Linux
# _IOC_* decoders the asahi code uses.
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
. "$ROOT/tools/env.sh"
what=${1:?usage: build-mesa.sh host|system [ninja args]}
shift

if [ ! -x "$MESA_VENV/bin/python" ]; then
	python3 -m venv "$MESA_VENV"
	"$MESA_VENV/bin/pip" install -q mako pyyaml packaging
fi
export PATH=$MESA_VENV/bin:/usr/local/llvm19/bin:$PATH
export PKG_CONFIG_PATH=/usr/local/llvm19/libdata/pkgconfig
setup() {
	meson setup "$@" \
	    "-Dc_args=-Wno-error=format -include $MESA/build-compat/freebsd_ioc.h" \
	    -Dc_link_args=-L/usr/local/lib -Dcpp_link_args=-L/usr/local/lib \
	    -Dvalgrind=disabled -Dlibunwind=disabled -Dbuild-tests=false
}

case $what in
host)
	B=$MESA_HOST
	# The configuration the Metal work was built with (the host tools for
	# the Darwin cross builds, plus air2nir and air_agx for shader tests).
	[ -f "$B/build.ninja" ] || setup "$B" "$MESA" --buildtype=debugoptimized \
	    -Dvulkan-drivers=asahi -Dgallium-drivers= -Dtools= -Dplatforms= \
	    -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dllvm=enabled \
	    -Dindium-include-dir="$DARLING/src/external/metal/deps/indium/include"
	ninja -C "$B" "$@"
	# The Metal shader tools are not default targets.
	[ $# -gt 0 ] || ninja -C "$B" src/compiler/air/air2nir src/asahi/metal/air_agx
	;;
system)
	B=$OBJ/mesa-system
	[ -f "$MESA_HOST/build.ninja" ] || { echo "build the host tools first: $0 host" >&2; exit 1; }
	export PATH=$MESA_HOST/src/compiler/clc:$MESA_HOST/src/compiler/spirv:$MESA_HOST/src/asahi/clc:$PATH
	[ -f "$B/build.ninja" ] || setup "$B" "$MESA" --buildtype=release \
	    --prefix=/usr/local -Db_ndebug=true \
	    -Dvulkan-drivers=asahi -Dgallium-drivers=asahi \
	    -Dplatforms=wayland,x11 -Degl=enabled -Dgbm=enabled -Dglx=dri \
	    -Dgles2=enabled -Dllvm=disabled -Dmesa-clc=system -Dprecomp-compiler=system \
	    -Dvideo-codecs= -Dgallium-va=disabled
	ninja -C "$B" "$@"
	rm -rf "$OBJ/mesa-system-dest"
	DESTDIR=$OBJ/mesa-system-dest meson install -C "$B" --no-rebuild --quiet
	echo "== staged in $OBJ/mesa-system-dest; install with graphics/install-mesa.sh"
	;;
*)
	echo "usage: build-mesa.sh host|system [ninja args]" >&2
	exit 2
	;;
esac
