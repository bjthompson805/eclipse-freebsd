#!/bin/sh
# One native SMP experiment through the proxy. A boot that resets is caught:
# its message buffer is read from RAM in the next m1n1 proxy window, then the
# Mac is recovered with a single-CPU proxy boot. Needs the proxy cable.
# Usage: smp-try.sh 'LOADER LINES' [label]     (env: MAC_IP, MB_HDR, MB_BUF, MB_SIZE)
set -u
ENV=$HOME/m1n1-env
FB=$ENV/freebsd
export M1N1DEVICE=/dev/cuaU0 PYTHONPATH=$HOME/code/m1n1/proxyclient
MAC_IP=${MAC_IP:?set MAC_IP}
OUT=$ENV/logs/smp-$(date +%Y%m%d-%H%M%S)-${2:-try}
mkdir -p "$OUT"
ssh -o ConnectTimeout=5 "$MAC_IP" 'sudo shutdown -r now' > /dev/null 2>&1
NATIVE_LOADER="$1" MAC_IP=$MAC_IP SSH_WAIT=0 sh "$FB/native.sh" > "$OUT/native.txt" 2>&1
# The experiment kernel boots from the FAT image (/boot/kernel/kernel); a reset
# brings m1n1's proxy device back first.
while [ -e /dev/cuaU0 ]; do sleep 0.5; done
t=0
while [ "$t" -lt 1500 ]; do
	if [ -e /dev/cuaU0 ]; then
		sleep 0.5
		timeout 30 "$ENV/bin/python" "$ENV/tools/msgbuf_dump.py" "$MB_HDR" "$MB_BUF" "$MB_SIZE" \
		    "$OUT/msgbuf.txt" > "$OUT/dump.txt" 2>&1
		echo "== $OUT: reset after ~$((t / 5)) s; dump: $(head -1 "$OUT/dump.txt")"
		NATIVE_LOADER='kern.smp.disabled="1"' MAC_IP=$MAC_IP SSH_WAIT=300 sh "$FB/native.sh" > "$OUT/recover.txt" 2>&1
		tail -1 "$OUT/recover.txt"
		exit 1
	fi
	if [ $((t % 25)) -eq 0 ] && ssh -o ConnectTimeout=3 -o BatchMode=yes "$MAC_IP" \
	    'sysctl -n kern.bootfile' 2>/dev/null | grep -qx /boot/kernel/kernel; then
		ssh "$MAC_IP" 'sysctl hw.ncpu kern.smp.active; dmesg' > "$OUT/dmesg.txt" 2>&1
		echo "== $OUT: booted ($(head -1 "$OUT/dmesg.txt"))"
		exit 0
	fi
	sleep 0.2
	t=$((t + 1))
done
echo "== $OUT: neither SSH nor a reset within the window"
exit 2
