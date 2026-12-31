#!/bin/sh
# Builds srtest (srtest.c, arm64e, linked by Darling's ld64 as pactest.sh
# does) and srevict (host), and runs them in the Apple jail, which must be
# running: the cases, then 30 s of stress, 640 programs started and killed
# and the cases again, all at once and with the cache's pages thrown out
# meanwhile. "srtest.sh build" only builds.
set -e
cd "$(dirname "$0")"
ROOT=$(cd ../.. && pwd)
. "$ROOT/tools/env.sh"
LD64=$DARLING_BUILD/src/external/cctools-port/cctools/ld64/src/aarch64-apple-darwin20-ld
B=$OBJ/srtest
mkdir -p "$B"
clang19 -target arm64e-apple-macos11 -isysroot $DARLING_SDK -O1 -Wall \
    -c srtest.c -o "$B/srtest.o"
$LD64 -arch arm64e -platform_version macos 11.0 11.0 \
    -syslibroot $DARLING_ROOT -o "$B/srtest" "$B/srtest.o" -lSystem
cc -O1 -Wall -o "$B/srevict" srevict.c
[ "$1" = build ] && exit 0

jls -j apple > /dev/null 2>&1 || { echo "the Apple jail isn't running"; exit 1; }
R=/compat/apple
CACHE=$R/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld
sudo cp "$B/srtest" $R/private/var/tmp/
T=/private/var/tmp/srtest
counts() { sysctl vm.pmap.shared 2> /dev/null || echo "(no shared tables)"; }
rc=0
sysctl vm.pmap.shared_tables 2> /dev/null || true
counts
echo "== cases"
sudo jexec apple $T || rc=1
counts
echo "== stress, storm and the cases at once, pages being thrown out"
sudo "$B/srevict" 30 $(sudo find $CACHE -type f -name 'dyld_shared_cache_arm64e*' \
    ! -name '*.map' ! -name '*.symbols' ! -name '*.atlas') &
P1=$!
sudo jexec apple $T storm 640 &
P2=$!
sudo jexec apple $T > "$B/cases.txt" &
P3=$!
sudo jexec apple $T stress 30 $(($(sysctl -n hw.ncpu) * 2)) || rc=1
wait $P1 || rc=1
wait $P2 || rc=1
wait $P3 || rc=1
grep -v '^ok' "$B/cases.txt"
counts
sudo rm -f $R$T
exit $rc
