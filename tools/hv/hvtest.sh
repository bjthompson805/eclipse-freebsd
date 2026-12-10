#!/bin/sh
# Hands-off hypervisor test: chainload patched m1n1 → arm WDT → run_guest.py → wait for Mac to return.
# Usage: [HV_WDT=secs] [GUEST_SECS=130] [INT_AFTER=secs] [HV_STDIN=file] [VUART_CMDS='cmd1; cmd2'] hvtest.sh <name> [run_guest args...]
#   (default guest: raw m1n1.bin on cpu6; VUART_CMDS is typed once at the first U-Boot "=>" prompt)
#   HV_LOG optionally sets the absolute hypervisor log path.
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
. "$ROOT/tools/env.sh"
NAME=${1:-hv}; [ $# -gt 0 ] && shift
[ $# -gt 0 ] || set -- -C 6 -r ../build/m1n1.bin
export PYTHONPATH=$PROXY
export USE_CLANG=1 ARCH=aarch64-none-elf PATH=$TOOLCHAIN_BIN:$PATH
LOG=${HV_LOG:-$LOGS/$NAME-$(date +%Y%m%d-%H%M%S)-$$.txt}
VUART=${LOG%.txt}-vuart.txt

wait_for_device() {
	i=0
	while [ ! -e /dev/cuaU0 ]; do
		if [ -n "${HV_DEVICE_TIMEOUT:-}" ] && [ "$i" -ge "$HV_DEVICE_TIMEOUT" ]; then
			echo "proxy device did not appear" >> "$LOG"
			return 1
		fi
		sleep 1
		i=$((i + 1))
	done
	sleep 2
}
wait_for_device || exit 1
cd "$PROXY" || exit $?
timeout 120 $PY tools/chainload.py -r ../build/m1n1.bin > "$LOG" 2>&1 || {
	status=$?
	echo "chainload failed; log $LOG" >&2
	exit "$status"
}
wait_for_device || exit 1
# HV_WDT_ALARM: arm short; the HV (m1n1 hv_tick) keeps restarting the count while it runs (~170 s max)
timeout 60 $PY $ROOT/tools/hv/wdt_arm.py ${HV_WDT_ALARM:-${HV_WDT:-40}} >> "$LOG" 2>&1

sh $ROOT/tools/hv/vuart_console.sh "$VUART" $(( ${GUEST_SECS:-130} + 10 )) "${VUART_CMDS:-}" &
echo "== run_guest $*" >> "$LOG"
timeout ${GUEST_SECS:-130} $PY tools/run_guest.py -m $ROOT/tools/hv/hv_wdt_guard.py "$@" < "${HV_STDIN:-/dev/null}" >> "$LOG" 2>&1 &
RG=$!
# INT_AFTER=secs: Ctrl-C the hypervisor after that long, so it stops the guest and dumps its state
# (timeout(1) passes the signal on to run_guest.py).
if [ -n "${INT_AFTER:-}" ]; then
	( sleep "$INT_AFTER"; echo "== SIGINT after ${INT_AFTER}s" >> "$LOG"; kill -INT "$RG" ) &
fi
status=0
wait "$RG" || status=$?
echo "== exit $status" >> "$LOG"
wait
# Wait for the Mac to come back (WDT or m1n1 crash reboot)
if [ "${HV_DEFER_PROXY_CHECK:-0}" != 1 ]; then
	i=0; while [ -e /dev/cuaU0 ] && [ $i -lt 200 ]; do i=$((i+1)); sleep 1; done
	while [ ! -e /dev/cuaU0 ]; do sleep 1; done
fi
echo "log: $LOG"
if [ -f "$VUART" ]; then
	echo "vuart: $VUART ($(wc -c < "$VUART") bytes)"
else
	echo "missing UART log: $VUART" >&2
	[ "$status" -ne 0 ] || status=1
fi
exit "$status"
