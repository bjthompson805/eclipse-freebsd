#!/bin/sh
# Builds pvfreetest as nocopytest.sh builds nocopytest.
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
    -c pvfreetest.m -o pvfreetest.o
ld64.lld19 -arch arm64 -platform_version macos 11.0 11.0 -syslibroot $R \
    -F$R/System/Library/Frameworks -o pvfreetest pvfreetest.o \
    -framework Metal -framework Foundation -lSystem -lobjc
rm -f pvfreetest.o
