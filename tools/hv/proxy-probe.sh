#!/bin/sh
# Reboot the Mac, catch the stub's proxy window and run a proxy script in it.
# Usage: proxy-probe.sh SCRIPT [ARGS...]   (output also in logs/probe-*.txt)
# A boot object with the boot menu (M5_BOOT_MENU) has no proxy window: pick
# "Start the m1n1 proxy" at the Mac's menu after the reboot.
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
. "$ROOT/tools/env.sh"
: "${MAC_IP:?set MAC_IP (the Mac's address) in local.env}"
export PYTHONPATH=$PROXY USE_CLANG=1 \
    ARCH=aarch64-none-elf PATH=$TOOLCHAIN_BIN:$PATH
LOG=$LOGS/probe-$(date +%Y%m%d-%H%M%S).txt
# Reboot into the stub's proxy window; re-send every 30 s in case the Mac was
# still booting when the first request went out.
t=0
while [ ! -e /dev/cuaU0 ]; do
	[ $((t % 100)) -eq 0 ] &&
	    (ssh -o ConnectTimeout=5 -o BatchMode=yes "$MAC_USER@$MAC_IP" 'sudo shutdown -r now' > /dev/null 2>&1 &)
	sleep 0.3; t=$((t + 1))
done
sleep 1.5
echo "# $*" > "$LOG"
timeout ${PROBE_TIMEOUT:-120} "$PY" "$@" 2>&1 | tee -a "$LOG"
echo "log: $LOG"
