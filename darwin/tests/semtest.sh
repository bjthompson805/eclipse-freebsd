#!/bin/sh
# Builds semtest (and hello) against Darling's SDK and the Darling root in
# /compat/darling: clang 19 compiles, ld64.lld 19 links with libSystem.
# DARWIN_CFLAGS adds compiler flags (include paths), DARWIN_LDFLAGS linker
# flags (libraries).
set -e
cd "$(dirname "$0")"
ROOT=$(cd ../.. && pwd)
. "$ROOT/tools/env.sh"
SDK=$DARLING_SDK
for p in ${*:-semtest hello}; do
	clang19 -target arm64-apple-macos11 -isysroot $SDK -O1 $DARWIN_CFLAGS \
	    -c $p.c -o $p.o
	ld64.lld19 -arch arm64 -platform_version macos 11.0 11.0 \
	    -syslibroot $DARLING_ROOT -o $p $p.o -lSystem $DARWIN_LDFLAGS
	rm -f $p.o
done
