#!/bin/sh
# Builds wltest against Darling's SDK plus the headers of the Mach-O host
# libraries (build-native-libs.sh's stage), linked against the stage (the
# Darling root has only the versioned names the program then loads).
set -e
cd "$(dirname "$0")"
ROOT=$(cd ../.. && pwd)
. "$ROOT/tools/env.sh"
SDK=$DARLING_SDK
STAGE=$NATIVE_STAGE
R=$DARLING_ROOT
clang19 -target arm64-apple-macos11 -isysroot $SDK -O1 \
    -I$STAGE/usr/lib/native/include -c wltest.c -o wltest.o
ld64.lld19 -arch arm64 -platform_version macos 11.0 11.0 -syslibroot $R \
    -L$STAGE/usr/lib/native -o wltest wltest.o \
    -lwayland-client -lwayland-cursor -lxkbcommon -lSystem
rm -f wltest.o
