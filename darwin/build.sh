#!/bin/sh
# Build the Darwin layer's userland: Darling (Apple's open-source userland
# and Darling's frameworks, for a native kernel), the Mach-O host libraries
# its GUI frameworks link (Wayland, X11, cairo, freetype, ...), and Mesa's
# OpenGL and Metal-on-AGX (Indium) as Mach-O. Runs natively on the Mac.
#
# Usage: darwin/build.sh [stage...]
#   cli      Darling's command-line component (libSystem, dyld, CF,
#            Foundation, launchd, ...): what the host libraries link against
#   native   the Mach-O host libraries (Darling's build-native-libs.sh;
#            downloads their sources)
#   mesa     Mesa for Darwin: GL/EGL into the native stage, then Indium
#            (needs graphics/build-mesa.sh host first)
#   gui      Darling again with the GUI frameworks, against the native stage
#   pvgpu    the Apple root's display: darwin-display-host (the paravirtual GPU's
#            host, its windows) and eclipse-darwin-display-agent (the Apple session's agent
#            for them), darwin/pvgpu/build.sh.  They link against the
#            installed root with the GUI frameworks: after gui's install.
#            And apple-open (darwin/apple), which starts the session, and
#            sepctl (tools/sep), which starts the Secure Enclave's driver.
#   (default: the first four, in that order)
#
# The stages link against an installed Darling root ($DARLING_ROOT,
# /compat/darling): install cli (darwin/install.sh) before native, and
# install again after gui. Needs mach.ko and darwin.ko loaded for anything
# that runs a Darwin program during the build.
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
. "$ROOT/tools/env.sh"
[ $# -gt 0 ] || set -- cli native mesa gui

configure() {
	mkdir -p "$DARLING_BUILD"
	cmake -S "$DARLING" -B "$DARLING_BUILD" -G Ninja \
	    -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCOMPONENTS="$1" \
	    -DDARLING_ARCHS=arm64 -DDARLING_BUILD_LINUX=OFF -DDARLING_NATIVE_KERNEL=ON \
	    ${2:+-DDARLING_NATIVE_MACHO_LIBS="$2"} "-DDARLING_NATIVE_PLACEHOLDERS=EGL;GL;GLU" \
	    -DENABLE_TESTS=OFF -DCMAKE_C_COMPILER=/usr/local/bin/clang19 \
	    -DCMAKE_CXX_COMPILER=/usr/local/bin/clang++19 > "$LOGS/darling-config.txt" 2>&1 ||
	    { tail -30 "$LOGS/darling-config.txt"; exit 1; }
}
build() {
	# ld64 (cctools-port) sometimes crashes on a link (a segfault); another
	# run links it. Twice in a row happened (2026-12-14, the gui stage's
	# xcselect clang++), so up to four runs.
	ninja -C "$DARLING_BUILD" > "$LOGS/darling-build.txt" 2>&1 ||
	    ninja -C "$DARLING_BUILD" >> "$LOGS/darling-build.txt" 2>&1 ||
	    ninja -C "$DARLING_BUILD" >> "$LOGS/darling-build.txt" 2>&1 ||
	    ninja -C "$DARLING_BUILD" >> "$LOGS/darling-build.txt" 2>&1 ||
	    { grep -A5 FAILED "$LOGS/darling-build.txt" | head -30; exit 1; }
}

for stage; do
	echo "== $stage"
	case $stage in
	cli)
		configure cli ""
		build
		;;
	native)
		# Darling's script calls the Darling root DARWIN_ROOT
		DARWIN_ROOT="$DARLING_ROOT" \
		    sh "$DARLING/src/native/macho/build-native-libs.sh" "$NATIVE_MACHO" \
		    > "$LOGS/native-libs.txt" 2>&1 || { tail -30 "$LOGS/native-libs.txt"; exit 1; }
		;;
	mesa)
		sh "$ROOT/darwin/metal/mesa-darwin-gl.sh" > "$LOGS/mesa-darwin-gl.txt" 2>&1 ||
		    { tail -30 "$LOGS/mesa-darwin-gl.txt"; exit 1; }
		sh "$ROOT/darwin/metal/mesa-darwin.sh" > "$LOGS/mesa-darwin.txt" 2>&1 ||
		    { tail -30 "$LOGS/mesa-darwin.txt"; exit 1; }
		cp "$OBJ/mesa-darwin/src/aurora/metal/indium/libindium_agx.dylib" \
		    "$NATIVE_STAGE/usr/lib/native/"
		;;
	gui)
		configure cli,gui_frameworks,gui_stubs "$NATIVE_STAGE"
		build
		;;
	pvgpu)
		sh "$ROOT/darwin/pvgpu/build.sh" darwin-display-host eclipse-darwin-display-agent \
		    > "$LOGS/pvgpu.txt" 2>&1 || { tail -30 "$LOGS/pvgpu.txt"; exit 1; }
		# apple-open, the command and the service's daemon (FreeBSD's)
		cc -O2 -Wall -o "$ROOT/darwin/apple/apple-open" \
		    "$ROOT/darwin/apple/apple-open.c" -ljail \
		    >> "$LOGS/pvgpu.txt" 2>&1 || { tail -30 "$LOGS/pvgpu.txt"; exit 1; }
		# darwin-video-host, macOS's video decoder (FreeBSD's too)
		sh "$ROOT/darwin/pvvideo/build.sh" \
		    >> "$LOGS/pvgpu.txt" 2>&1 || { tail -30 "$LOGS/pvgpu.txt"; exit 1; }
		# darwin-fairplay-host, for macOS's iCloud sign-in (FreeBSD's too)
		sh "$ROOT/darwin/fairplay/build.sh" \
		    >> "$LOGS/pvgpu.txt" 2>&1 || { tail -30 "$LOGS/pvgpu.txt"; exit 1; }
		# sepctl, with which the service starts the Secure Enclave's driver
		cc -O2 -Wall -idirafter "$SRC/sys" -o "$ROOT/tools/sep/sepctl" \
		    "$ROOT/tools/sep/sepctl.c" -lgeom \
		    >> "$LOGS/pvgpu.txt" 2>&1 || { tail -30 "$LOGS/pvgpu.txt"; exit 1; }
		;;
	*)
		echo "unknown stage $stage" >&2
		exit 2
		;;
	esac
done
echo "== built; install with darwin/install.sh (as root)"
