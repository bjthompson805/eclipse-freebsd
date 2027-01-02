#!/bin/sh
# Builds foundtest, or the test named as $1 (nettest), in Objective-C against
# Darling's SDK headers, linked against the frameworks installed in
# /compat/darling; $2: one more framework (Metal).
set -e
cd "$(dirname "$0")"
T=${1:-foundtest}
ROOT=$(cd ../.. && pwd)
. "$ROOT/tools/env.sh"
SDK=$DARLING_SDK
R=$DARLING_ROOT
# Stock clang doesn't look inside umbrella frameworks (<AE/AE.h>): -F to them.
clang19 -target arm64-apple-macos11 -isysroot $SDK -fobjc-arc -O1 \
    -F$SDK/System/Library/Frameworks/CoreServices.framework/Frameworks \
    -F$SDK/System/Library/Frameworks/ApplicationServices.framework/Frameworks \
    -c $T.m -o $T.o
ld64.lld19 -arch arm64 -platform_version macos 11.0 11.0 -syslibroot $R \
    -F$R/System/Library/Frameworks -o $T $T.o \
    -framework Foundation -framework CoreServices -framework CoreFoundation \
    -framework Security ${2:+-framework "$2"} -lSystem -lobjc
rm -f $T.o
