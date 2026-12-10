#!/bin/sh
# Time native SMP boots in consecutive proxy windows, one per checkpoint
# argument (0 = no checkpoint). Prints seconds from chainload to reset.
cd ~/m1n1-env
LOG=logs/smp-time-$(date +%Y%m%d-%H%M%S).txt
for cp; do
	NATIVE_LOADER="kern.smp.disabled=\"0\"
hw.ncpu=\"2\"
debug.m5smp_stop=\"$cp\"" SSH_WAIT=0 sh freebsd/native.sh >> "$LOG" 2>&1
	start=$(date +%s)
	while [ -e /dev/cuaU0 ]; do sleep 0.2; done
	while [ ! -e /dev/cuaU0 ] && [ $(( $(date +%s) - start )) -lt 150 ]; do sleep 0.2; done
	echo "checkpoint $cp: reset after $(( $(date +%s) - start )) s" | tee -a "$LOG"
done
NATIVE_LOADER='kern.smp.disabled="1"' SSH_WAIT=300 sh freebsd/native.sh >> "$LOG" 2>&1
tail -1 "$LOG"
