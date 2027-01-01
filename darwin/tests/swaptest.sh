#!/bin/sh
# Builds swaptest (swaptest.c, arm64e, as srtest.sh does) and runs it in the
# Apple jail, which must be running, while macOS's memory is swept out to swap
# every 2 seconds (compat.darwin.idle_sweep).  Usage: swaptest.sh [SECS]
set -e
cd "$(dirname "$0")"
ROOT=$(cd ../.. && pwd)
. "$ROOT/tools/env.sh"
LD64=$DARLING_BUILD/src/external/cctools-port/cctools/ld64/src/aarch64-apple-darwin20-ld
B=$OBJ/swaptest
mkdir -p "$B"
clang19 -target arm64e-apple-macos11 -isysroot $DARLING_SDK -O1 -Wall \
    -fptrauth-calls -fptrauth-intrinsics -c swaptest.c -o "$B/swaptest.o"
$LD64 -arch arm64e -platform_version macos 11.0 11.0 \
    -syslibroot $DARLING_ROOT -o "$B/swaptest" "$B/swaptest.o" -lSystem

jls -j apple > /dev/null 2>&1 || { echo "the Apple jail isn't running"; exit 1; }
[ "$(sysctl -n vm.nswapdev)" != 0 ] || { echo "there is no swap"; exit 1; }
T=/private/var/tmp/swaptest
sudo cp "$B/swaptest" /compat/apple$T
mb() { echo $(($(sysctl -n "$1") / 256)); }
w=$(mb compat.darwin.idle_data_written) r=$(mb vm.stats.vm.v_swappgsin)
sudo jexec apple $T "${1:-35}" &
P=$!
while kill -0 $P 2> /dev/null; do
	sudo sysctl compat.darwin.idle_sweep=1 > /dev/null 2>&1 || true
	sleep 2
done
rc=0
wait $P || rc=$?
echo "written to swap meanwhile: $(($(mb compat.darwin.idle_data_written) - w)) MB," \
    "read back: $(($(mb vm.stats.vm.v_swappgsin) - r)) MB"
sudo rm -f /compat/apple$T
exit $rc
