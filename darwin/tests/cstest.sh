#!/bin/sh
# Builds cstest (ld64.lld's ad-hoc signature) and cstest-unsigned
# (-no_adhoc_codesign) against Darling's SDK and the frameworks installed in
# /compat/darling, then runs cstest.
set -e
cd "$(dirname "$0")"
ROOT=$(cd ../.. && pwd)
. "$ROOT/tools/env.sh"
SDK=$DARLING_SDK
R=$DARLING_ROOT
clang19 -target arm64-apple-macos11 -isysroot $SDK -O1 -c cstest.m -o cstest.o
for v in "cstest" "cstest-unsigned -no_adhoc_codesign"; do
	set -- $v
	ld64.lld19 -arch arm64 -platform_version macos 11.0 11.0 -syslibroot $R \
	    -F$R/System/Library/Frameworks -o $1 cstest.o $2 \
	    -framework CoreFoundation -framework Security -lSystem
done
rm -f cstest.o
./cstest
