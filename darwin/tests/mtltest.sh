#!/bin/sh
# mtltest.sh [NAME]: builds mtltest, or NAME (Objective-C, Metal), against
# Darling's SDK, linked against the frameworks installed in /compat/darling
# (Metal.framework built with the native AGX Indium).
set -e
T=${1:-mtltest}
cd "$(dirname "$0")"
ROOT=$(cd ../.. && pwd)
. "$ROOT/tools/env.sh"
SDK=$DARLING_SDK
R=$DARLING_ROOT
clang19 -target arm64-apple-macos11 -isysroot $SDK -fobjc-arc -O1 \
    -F$SDK/System/Library/Frameworks/CoreServices.framework/Frameworks \
    -F$SDK/System/Library/Frameworks/ApplicationServices.framework/Frameworks \
    -c "$T.m" -o "$T.o"
ld64.lld19 -arch arm64 -platform_version macos 11.0 11.0 -syslibroot $R \
    -F$R/System/Library/Frameworks -o "$T" "$T.o" \
    -framework Metal -framework Foundation -lSystem -lobjc
rm -f "$T.o"
