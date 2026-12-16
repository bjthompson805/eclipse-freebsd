#!/bin/sh
# Builds readtest (Objective-C, Metal) against Darling's SDK, linked
# against the frameworks installed in /compat/darling (Metal.framework on
# the native AGX Indium).
set -e
cd "$(dirname "$0")"
ROOT=$(cd ../.. && pwd)
. "$ROOT/tools/env.sh"
SDK=$DARLING_SDK
R=$DARLING_ROOT
clang19 -target arm64-apple-macos11 -isysroot $SDK -fobjc-arc -O1 -I. \
    -Wno-nullability-completeness \
    -F$SDK/System/Library/Frameworks/CoreServices.framework/Frameworks \
    -F$SDK/System/Library/Frameworks/ApplicationServices.framework/Frameworks \
    -c readtest.m -o readtest.o
ld64.lld19 -arch arm64 -platform_version macos 11.0 11.0 -syslibroot $R \
    -F$R/System/Library/Frameworks -o readtest readtest.o \
    -framework Metal -framework Foundation -lSystem -lobjc
rm -f readtest.o
