#!/bin/sh
# Builds the paravirtual GPU's host-side programs (Darwin binaries, run on
# the Darling side) as semtest.sh builds the tests: clang 19 against
# Darling's SDK, ld64.lld 19 with libSystem.  IOKit's MIG client stubs
# come from ../tests/iokit_user.c (xnu's device.defs).
set -e
cd "$(dirname "$0")"
ROOT=$(cd ../.. && pwd)
. "$ROOT/tools/env.sh"
SDK=$DARLING_SDK
for p in ${*:-pvgpucap}; do
	clang19 -target arm64-apple-macos11 -isysroot $SDK -O1 -I../tests \
	    -c $p.c -o $p.o
	ld64.lld19 -arch arm64 -platform_version macos 11.0 11.0 \
	    -syslibroot $DARLING_ROOT -o $p $p.o -lSystem
	rm -f $p.o
done
