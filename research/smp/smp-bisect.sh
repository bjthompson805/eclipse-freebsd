#!/bin/sh
# Binary-search the M5SMP checkpoints in consecutive proxy windows: chainload
# an experiment, time until the Mac resets back into m1n1, chainload the next.
# A checkpoint that is reached waits 20 s before resetting; the plain failure
# resets within ~12 s of the chainload. Needs the proxy cable.
cd ~/m1n1-env
set -- 1 2 10 11 12 13 14 15 16 17
cps="$*"; lo=0; hi=$#
idx() { i=$1; shift; for c; do [ $i -eq 0 ] && { echo $c; return; }; i=$((i-1)); done; }
LOG=logs/smp-bisect-$(date +%Y%m%d-%H%M%S).txt
while [ "$lo" -lt "$hi" ]; do
	mid=$(( (lo + hi) / 2 ))
	cp=$(idx $mid $cps)
	NATIVE_LOADER="kern.smp.disabled=\"0\"
hw.ncpu=\"2\"
debug.m5smp_stop=\"$cp\"" SSH_WAIT=0 sh freebsd/native.sh >> "$LOG" 2>&1
	start=$(date +%s)
	while [ -e /dev/cuaU0 ]; do sleep 0.2; done
	while [ ! -e /dev/cuaU0 ] && [ $(( $(date +%s) - start )) -lt 150 ]; do sleep 0.2; done
	t=$(( $(date +%s) - start ))
	echo "checkpoint $cp: reset after $t s" | tee -a "$LOG"
	if [ "$t" -ge 150 ]; then echo "no reset: booted?" | tee -a "$LOG"; exit 2; fi
	if [ "$t" -ge 28 ]; then lo=$((mid + 1)); else hi=$mid; fi
done
echo "first checkpoint NOT reached: $(idx $lo $cps) (last reached: $( [ $lo -gt 0 ] && idx $((lo-1)) $cps || echo none))" | tee -a "$LOG"
# Leave the Mac booting single-CPU.
NATIVE_LOADER='kern.smp.disabled="1"' SSH_WAIT=300 sh freebsd/native.sh >> "$LOG" 2>&1
tail -1 "$LOG"
