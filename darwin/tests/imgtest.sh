#!/bin/sh
# Builds imgtest (Objective-C, AppKit + ImageIO) against Darling's SDK, linked
# against the frameworks installed in /compat/darling.
set -e
cd "$(dirname "$0")"
ROOT=$(cd ../.. && pwd)
. "$ROOT/tools/env.sh"
SDK=$DARLING_SDK
R=$DARLING_ROOT
clang19 -target arm64-apple-macos11 -isysroot $SDK -fobjc-arc -O1 \
    -F$SDK/System/Library/Frameworks/CoreServices.framework/Frameworks \
    -F$SDK/System/Library/Frameworks/ApplicationServices.framework/Frameworks \
    -c imgtest.m -o imgtest.o
ld64.lld19 -arch arm64 -platform_version macos 11.0 11.0 -syslibroot $R \
    -F$R/System/Library/Frameworks -o imgtest imgtest.o \
    -framework AppKit -framework Foundation -framework CoreFoundation \
    -framework ApplicationServices -framework ImageIO -lSystem -lobjc
rm -f imgtest.o
