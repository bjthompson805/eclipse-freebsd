#!/bin/sh
# Builds throwlog.dylib (throwlog.c), which logs every C++ exception a
# Darwin process throws; see throwlog.c for its use.
set -e
cd "$(dirname "$0")"
ROOT=$(cd ../.. && pwd)
. "$ROOT/tools/env.sh"
SDK=$DARWIN_SDK
clang19 -target arm64-apple-macos11 -isysroot $SDK -O1 -c throwlog.c \
    -o throwlog.o
ld64.lld19 -arch arm64 -platform_version macos 11.0 11.0 -dylib \
    -syslibroot /compat/darwin -install_name throwlog.dylib \
    -o throwlog.dylib throwlog.o -lSystem -lc++abi
rm -f throwlog.o
