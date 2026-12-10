#!/bin/sh
# Boot the breadcrumb U-Boot and decode how far it got from the watchdog reset delay.
# Usage: crumbtest.sh [dtb]
set -u
ENV=$HOME/m1n1-env
PROXY=$HOME/code/m1n1/proxyclient
DTB=${1:-$ENV/dtb/t8142-j815.dtb}
BOOT_SECS=6.7 # watchdog reset → m1n1 back on USB (measured 2026-11-17)
export M1N1DEVICE=/dev/cuaU0 PYTHONPATH=$PROXY
export USE_CLANG=1 ARCH=aarch64-none-elf PATH=$ENV/bin-tools:$PATH

while [ ! -e /dev/cuaU0 ]; do sleep 1; done; sleep 2
cd "$PROXY"
echo "== chainloading patched m1n1"
timeout 120 $ENV/bin/python tools/chainload.py -r ../build/m1n1.bin > $ENV/logs/crumb-chainload.txt 2>&1 || { echo chainload failed; exit 1; }
while [ ! -e /dev/cuaU0 ]; do sleep 1; done; sleep 2

$ENV/bin/python -I $ENV/tools/usbwatch.py /dev/cuaU0 300 > $ENV/logs/crumb-gap.txt & W=$!
# -n: patched m1n1 already running; fallback watchdog 170 s in case U-Boot never reaches crumb 1
$ENV/mtest.sh -n -w 170 crumbs tools/linux.py --no-smp --compression none \
	~/code/u-boot/build-crumbs/u-boot-nodtb.bin "$DTB" > /dev/null
wait $W
cat $ENV/logs/crumb-gap.txt
gap=$(awk '{print $NF}' $ENV/logs/crumb-gap.txt)
n=$(echo "($gap - $BOOT_SECS - 8) / 1.2" | bc -l)
printf "== last breadcrumb ≈ %.1f\n" "$n"
r=$(printf "%.0f" "$n")
grep -E "^($((r - 1))|$r|$((r + 1))) " $ENV/crumbs-map.txt
