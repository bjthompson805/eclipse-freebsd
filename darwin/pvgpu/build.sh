#!/bin/sh
# Builds the paravirtual GPU's host-side programs (Darwin binaries, run on
# the Darling side) as semtest.sh builds the tests: clang 19 against
# Darling's SDK, ld64.lld 19 with libSystem.  IOKit's MIG client stubs
# come from ../tests/iokit_user.c (xnu's device.defs).  An Objective-C
# program (NAME.m) is linked against /compat/darling's Metal and Foundation
# (as ../tests/mtltest.sh), so it runs on Indium.
#
# darwin-display-host's display window (pvgpudisplay.c) is a Wayland client: the
# protocols' code is generated with the host's wayland-scanner into
# obj/pvgpu, and it links Darling's native libwayland-client and libdrm
# (Mach-O builds of them, /compat/darling/usr/lib/native).
set -e
cd "$(dirname "$0")"
ROOT=$(cd ../.. && pwd)
. "$ROOT/tools/env.sh"
SDK=$DARLING_SDK
R=$DARLING_ROOT
FW=$SDK/System/Library/Frameworks
NATIVE=$ROOT/obj/native-macho/stage/usr/lib/native
GEN=$ROOT/obj/pvgpu
WP=/usr/local/share/wayland-protocols

# pvgpudisplay.o and the protocols' objects, for darwin-display-host
display_objs() {
	mkdir -p $GEN
	for x in stable/xdg-shell/xdg-shell stable/viewporter/viewporter \
	    stable/linux-dmabuf/linux-dmabuf-v1; do
		n=$(basename $x)
		wayland-scanner client-header $WP/$x.xml $GEN/$n-client-protocol.h
		wayland-scanner private-code $WP/$x.xml $GEN/$n-protocol.c
		clang19 -target arm64-apple-macos11 -isysroot $SDK -O1 \
		    -I$NATIVE/include -c $GEN/$n-protocol.c -o $GEN/$n-protocol.o
	done
	clang19 -target arm64-apple-macos11 -isysroot $SDK -O1 -Wall \
	    -I$GEN -I$NATIVE/include -I$NATIVE/include/libdrm \
	    -I$ROOT/graphics/mesa/include/drm-uapi \
	    -c pvgpudisplay.c -o $GEN/pvgpudisplay.o
	DISPLAY_OBJS="$GEN/pvgpudisplay.o $GEN/xdg-shell-protocol.o
	    $GEN/viewporter-protocol.o $GEN/linux-dmabuf-v1-protocol.o"
	DISPLAY_LIBS="-L$R/usr/lib/native -lwayland-client -ldrm"
}

#
# eclipse-darwin-display-agent runs in the Apple root, not Darling's (rc.d/darwin puts it
# there): it is linked the same way and loads Apple's frameworks itself.
for p in ${*:-pvgpucap darwin-display-host eclipse-darwin-display-agent}; do
	DISPLAY_OBJS= DISPLAY_LIBS=
	[ $p = darwin-display-host ] && display_objs
	if [ -f $p.m ]; then
		clang19 -target arm64-apple-macos11 -isysroot $SDK -fobjc-arc \
		    -O1 -I../tests -Wno-nullability-completeness \
		    -F$FW/CoreServices.framework/Frameworks \
		    -F$FW/ApplicationServices.framework/Frameworks \
		    -c $p.m -o $p.o
		ld64.lld19 -arch arm64 -platform_version macos 11.0 11.0 \
		    -syslibroot $R -F$R/System/Library/Frameworks -o $p $p.o \
		    $DISPLAY_OBJS -framework Metal -framework Foundation \
		    $DISPLAY_LIBS -lSystem -lobjc
	else
		clang19 -target arm64-apple-macos11 -isysroot $SDK -O1 \
		    -I../tests -c $p.c -o $p.o
		ld64.lld19 -arch arm64 -platform_version macos 11.0 11.0 \
		    -syslibroot $R -o $p $p.o -lSystem
	fi
	rm -f $p.o
done
