#!/bin/sh
# Chainload a native test image, and when the Mac comes back into the stub's
# proxy window (a reset, or the report rc's own reboot), dump all SMC keys in
# that window. Usage: try-then-dump.sh IMAGE OUTFILE
set -u
IMG=$1; OUT=$2; MAC_IP=${MAC_IP:?set MAC_IP}
cd ~/m1n1-env
export M1N1DEVICE=/dev/cuaU0 PYTHONPATH=$HOME/code/m1n1/proxyclient USE_CLANG=1 \
    ARCH=aarch64-none-elf PATH=$HOME/m1n1-env/bin-tools:$PATH
LOG=$(mktemp -t try-dump)
t=0
while [ ! -e /dev/cuaU0 ]; do
	[ $((t % 100)) -eq 0 ] &&
	    (ssh -o ConnectTimeout=5 -o BatchMode=yes "$MAC_IP" 'sudo shutdown -r now' > /dev/null 2>&1 &)
	sleep 0.3; t=$((t + 1))
done
sleep 1.5
(cd "$HOME/code/m1n1/proxyclient" && "$HOME/m1n1-env/bin/python" tools/chainload.py -r "$IMG" > "$LOG" 2>&1 &)
t=0
until grep -q 'Waiting for reconnection\|Error\|Traceback' "$LOG" || [ $t -ge 300 ]; do sleep 0.3; t=$((t + 1)); done
pkill -f 'tools/chainload.py'
start=$(date +%s)
# test m1n1's own window opens and closes (payload boot = T0)
while [ ! -e /dev/cuaU0 ] && [ $(( $(date +%s) - start )) -lt 30 ]; do sleep 0.2; done
while [ -e /dev/cuaU0 ] && [ $(( $(date +%s) - start )) -lt 90 ]; do sleep 0.2; done
start=$(date +%s)
while [ ! -e /dev/cuaU0 ]; do
	[ $(( $(date +%s) - start )) -lt 400 ] || { echo "proxy window never came back"; exit 1; }
	sleep 0.1
done
echo "proxy window back $(( $(date +%s) - start )) s after the payload boot; dumping SMC"
sleep 1
timeout 900 "$HOME/m1n1-env/bin/python" tools/smc_dump.py "$OUT" 2>&1 | tail -2
