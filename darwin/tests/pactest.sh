#!/bin/sh
# Build pactest twice (pactest.c): pactest, plain arm64 (linked by lld,
# like the other tests), and pactest-e, arm64e (linked by Darling's ld64:
# lld writes arm64e as plain arm64). pactest runs here (the Darling root)
# and, with pactest-e, in the Apple jail if it's running (copied to its
# /private/var/tmp); pactest-e needs that arm64e userland, Darling's is
# arm64.
set -e
cd "$(dirname "$0")"
ROOT=$(cd ../.. && pwd)
. "$ROOT/tools/env.sh"
SDK=$DARLING_SDK
LD64=$DARLING_BUILD/src/external/cctools-port/cctools/ld64/src/aarch64-apple-darwin20-ld
clang19 -target arm64-apple-macos11 -isysroot $SDK -O1 -c pactest.c \
    -o pactest.o
ld64.lld19 -arch arm64 -platform_version macos 11.0 11.0 \
    -syslibroot $DARLING_ROOT -o pactest pactest.o -lSystem
clang19 -target arm64e-apple-macos11 -isysroot $SDK -O1 -c pactest.c \
    -o pactest-e.o
$LD64 -arch arm64e -platform_version macos 11.0 11.0 \
    -syslibroot $DARLING_ROOT -o pactest-e pactest-e.o -lSystem
rm -f pactest.o pactest-e.o
cc -O1 -o pactest-fbsd pactest-fbsd.c
rc=0
./pactest-fbsd || rc=1
./pactest || rc=1
if jls -j apple > /dev/null 2>&1; then
	echo "== in the Apple jail"
	sudo cp pactest pactest-e /compat/apple/private/var/tmp/
	sudo jexec apple /private/var/tmp/pactest || rc=1
	sudo jexec apple /private/var/tmp/pactest-e || rc=1
fi
exit $rc
