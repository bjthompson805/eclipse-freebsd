#!/bin/sh
# Boot the reporting RAM root natively through the proxy, once per loader
# setting, back to back: each image is built before its proxy window opens,
# and the next one is chainloaded in the window the previous report's reboot
# opens. Reports (dmesg etc.) arrive on port 9999.
# Usage: mfs-report.sh OUTPREFIX 'LOADER LINES' ['LOADER LINES'...]
# RMFS: the reporting RAM root (report.rc as /etc/rc), gzipped.
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
. "$ROOT/tools/env.sh"
cd "$ROOT"
: "${RMFS:?set RMFS to the reporting mfsroot.gz}" "${MAC_IP:?set MAC_IP in local.env}"
prefix=$1; shift
n=0
for lines; do
	n=$((n + 1)); out=$prefix-$n.txt; rm -f "$out"
	pkill -f 'nc -l 9999' 2>/dev/null
	(nc -l 9999 > "$out" &)
	# Builds first, then waits for /dev/cuaU0 and chainloads.
	BOOT_DISK_SIZE=96m NATIVE_MFSROOT=$RMFS NATIVE_LOADER="$lines" SSH_WAIT=0 \
	    sh boot/native.sh > "$out.native" 2>&1 &
	# Only the first run may need the Mac rebooted out of a normal boot.
	[ $n -eq 1 ] && { sleep 20; ssh -o ConnectTimeout=5 "$MAC_USER@$MAC_IP" 'sudo shutdown -r now' > /dev/null 2>&1; }
	wait
	t=0
	while pgrep -f 'nc -l 9999' > /dev/null && [ $t -lt 240 ]; do sleep 2; t=$((t + 2)); done
	echo "== $out: $(grep -m1 hw.ncpu "$out") $(grep -E 'nvme0: (RTKit up|no RTKit HELLO|starting stopped IOP)' "$out" | tr '\n' ' ')"
done
