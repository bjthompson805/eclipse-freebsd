#!/bin/sh
# Chainload a prebuilt native image (an NVMe-prime m1n1 build) in the next
# proxy window and cut the proxy connection, so it times out of its own
# window, primes ANS and boots unattended. Reports whether FreeBSD comes up
# (SSH) or the Mac reset back to its normal boot.
# Usage: proxy-try.sh IMAGE [MAC_IP]
set -u
IMG=$1; MAC_IP=${2:-${MAC_IP:?supply the address of the Mac}}
LOG=$(mktemp -t proxy-try)
export M1N1DEVICE=/dev/cuaU0 PYTHONPATH=$HOME/code/m1n1/proxyclient USE_CLANG=1 \
    ARCH=aarch64-none-elf PATH=$HOME/m1n1-env/bin-tools:$PATH
# Reboot the Mac into the stub's proxy window; retry every 30 s in case it was
# still booting from the previous test when the first request went out.
t=0
while [ ! -e /dev/cuaU0 ]; do
	[ $((t % 100)) -eq 0 ] &&
	    (ssh -o ConnectTimeout=5 -o BatchMode=yes "$MAC_IP" 'sudo shutdown -r now' > /dev/null 2>&1 &)
	sleep 0.3; t=$((t + 1))
done
sleep 1.5
[ -n "${FILM:-}" ] && echo "ACTION: start filming the Mac screen now; stop when it goes black or reboots"
(cd "$HOME/code/m1n1/proxyclient" && "$HOME/m1n1-env/bin/python" tools/chainload.py -r "$IMG" > "$LOG" 2>&1 &)
t=0
until grep -q 'Waiting for reconnection\|Error\|Traceback' "$LOG" || [ $t -ge 300 ]; do sleep 0.3; t=$((t + 1)); done
pkill -f 'tools/chainload.py'
grep -m1 -E 'Waiting for reconnection|Error|Traceback' "$LOG"
start=$(date +%s)
# The test m1n1's own proxy window opens a few seconds after the jump and
# closes when it boots the payload (device gone): that is T0. The device coming
# back later means the Mac reset into the stub's m1n1 (a failed boot, or the
# report RAM root's own reboot).
while [ ! -e /dev/cuaU0 ] && [ $(( $(date +%s) - start )) -lt 30 ]; do sleep 0.2; done
while [ -e /dev/cuaU0 ] && [ $(( $(date +%s) - start )) -lt 90 ]; do sleep 0.2; done
gone=$(( $(date +%s) - start ))
echo "test m1n1 booted its payload $gone s after the cut"
start=$(date +%s)
# Wait for the stub's proxy window (a reset, or the report rc's own reboot)
# and connect to it at once, so the stub stays in its proxy and FreeBSD never
# boots: the next test starts from there with no extra reboot.
until [ -e /dev/cuaU0 ]; do
	[ $(( $(date +%s) - start )) -lt 400 ] || { echo "proxy window not back in 400 s"; exit 1; }
	sleep 0.1
done
echo "proxy window back $(( $(date +%s) - start )) s after the payload boot (reset, or the report's reboot)"
if "$HOME/m1n1-env/bin/python" -c "from m1n1.setup import *; print('held')" 2>/dev/null | grep -q held; then
	echo "Mac kept in the stub proxy"
else
	echo "could not hold the proxy window; the Mac will boot FreeBSD"
fi
