#!/bin/sh
# Builds the paravirtual GPU's host-side programs (Darwin binaries, run on
# the Darling side) as semtest.sh builds the tests: clang 19 against
# Darling's SDK, ld64.lld 19 with libSystem.  IOKit's MIG client stubs
# come from ../tests/iokit_user.c (xnu's device.defs).  An Objective-C
# program (NAME.m) is linked against /compat/darling's Metal and Foundation
# (as ../tests/mtltest.sh), so it runs on Indium.
set -e
cd "$(dirname "$0")"
ROOT=$(cd ../.. && pwd)
. "$ROOT/tools/env.sh"
SDK=$DARLING_SDK
R=$DARLING_ROOT
FW=$SDK/System/Library/Frameworks
for p in ${*:-pvgpucap pvgpuhost}; do
	if [ -f $p.m ]; then
		clang19 -target arm64-apple-macos11 -isysroot $SDK -fobjc-arc \
		    -O1 -I../tests -Wno-nullability-completeness \
		    -F$FW/CoreServices.framework/Frameworks \
		    -F$FW/ApplicationServices.framework/Frameworks \
		    -c $p.m -o $p.o
		ld64.lld19 -arch arm64 -platform_version macos 11.0 11.0 \
		    -syslibroot $R -F$R/System/Library/Frameworks -o $p $p.o \
		    -framework Metal -framework Foundation -lSystem -lobjc
	else
		clang19 -target arm64-apple-macos11 -isysroot $SDK -O1 \
		    -I../tests -c $p.c -o $p.o
		ld64.lld19 -arch arm64 -platform_version macos 11.0 11.0 \
		    -syslibroot $R -o $p $p.o -lSystem
	fi
	rm -f $p.o
done
