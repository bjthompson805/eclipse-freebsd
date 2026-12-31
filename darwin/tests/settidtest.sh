#!/bin/sh
# Builds settidtest (settidtest.c, as srtest.sh does) and runs it in the Apple
# jail, which must be running: the kernel's credentials must not grow by one
# for each thread or process that ends with a settid(2) identity.
set -e
cd "$(dirname "$0")"
ROOT=$(cd ../.. && pwd)
. "$ROOT/tools/env.sh"
LD64=$DARLING_BUILD/src/external/cctools-port/cctools/ld64/src/aarch64-apple-darwin20-ld
B=$OBJ/settidtest
N=200
mkdir -p "$B"
# (signed function pointers, for pthread_create; syscall() is deprecated there)
clang19 -target arm64e-apple-macos11 -isysroot $DARLING_SDK -O1 -Wall \
    -fptrauth-calls -fptrauth-intrinsics -Wno-deprecated-declarations \
    -c settidtest.c -o "$B/settidtest.o"
$LD64 -arch arm64e -platform_version macos 11.0 11.0 \
    -syslibroot $DARLING_ROOT -o "$B/settidtest" "$B/settidtest.o" -lSystem

jls -j apple > /dev/null 2>&1 || { echo "the Apple jail isn't running"; exit 1; }
T=/private/var/tmp/settidtest
sudo cp "$B/settidtest" /compat/apple$T
creds() { vmstat -m | awk '$1 == "cred" { print $2 }'; }
rc=0
for how in thread exit exec; do
	before=$(creds)
	if ! sudo jexec apple $T $how $N; then
		echo "FAILED: $how: the program"
		rc=1
		continue
	fi
	sleep 1
	grown=$(($(creds) - before))
	# macOS makes and frees some of its own meanwhile
	if [ $grown -lt $((N / 2)) ]; then
		echo "ok: $how: $grown more credentials after $N"
	else
		echo "FAILED: $how: $grown more credentials after $N"
		rc=1
	fi
done
sudo rm -f /compat/apple$T
exit $rc
