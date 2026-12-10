#!/bin/sh
# Builds the freestanding arm64 macOS test programs with base clang + ld64.lld
# (no Xcode, no libSystem). ld64.lld can't link -static, so they carry LC_MAIN +
# LC_LOAD_DYLINKER like any macOS program: run with sysctl compat.darwin.nodyld=1
# until darwin.ko loads dyld.
set -e
cd "$(dirname "$0")"
CC="clang19 -target arm64-apple-macos11 -ffreestanding -fno-stack-protector -O1"
LD="ld64.lld19 -arch arm64 -platform_version macos 11.0 11.0 -e _main"
$CC -c darwintest.c -o darwintest.o
$LD -o darwintest darwintest.o
# A universal copy: x86_64 stub slice first, so the loader has to pick arm64.
printf 'int main(void){return 0;}\n' | clang19 -target x86_64-apple-macos11 \
	-ffreestanding -c -x c - -o stub-x86.o
ld64.lld19 -arch x86_64 -platform_version macos 11.0 11.0 -e _main -o stub-x86 stub-x86.o
llvm-lipo19 -create stub-x86 darwintest -output darwintest-fat
rm -f *.o stub-x86
file darwintest darwintest-fat
