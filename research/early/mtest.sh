#!/bin/sh
# Hands-off test cycle on the Mac:
#   wait for m1n1 on USB → (chainload patched m1n1) → arm watchdog → run a proxyclient tool
#   → if the payload hangs or crashes, the watchdog reboots the Mac back into m1n1.
#
# Usage: mtest.sh [-w secs] [-n] <name> <proxyclient tool> [tool args...]
#   -w secs  watchdog timeout (default 45, max ~178)
#   -n       don't chainload ~/code/m1n1/build/m1n1.bin first (use the m1n1 already running)
# Example: mtest.sh uboot tools/linux.py --no-smp --compression none \
#              ~/code/u-boot/u-boot-nodtb.bin ~/m1n1-env/dtb/t8142-j815.dtb
set -u

WDT=45
CHAINLOAD=1
while getopts "w:n" o; do
	case $o in
	w) WDT=$OPTARG ;;
	n) CHAINLOAD=0 ;;
	*) exit 2 ;;
	esac
done
shift $((OPTIND - 1))
[ $# -ge 2 ] || { sed -n 2,11p "$0"; exit 2; }
NAME=$1; shift

ENV=$HOME/m1n1-env
PROXY=$HOME/code/m1n1/proxyclient
DEV=/dev/cuaU0
LOGDIR=$ENV/logs
mkdir -p "$LOGDIR"
LOG=$LOGDIR/$NAME-$(date +%Y%m%d-%H%M%S).txt
PY=$ENV/bin/python

export M1N1DEVICE=$DEV PYTHONPATH=$PROXY
export USE_CLANG=1 ARCH=aarch64-none-elf PATH=$ENV/bin-tools:$PATH

wait_dev() { # wait_dev <secs>
	i=0
	while [ ! -e $DEV ]; do
		i=$((i + 1)); [ $i -gt "$1" ] && return 1; sleep 1
	done
	sleep 2 # let m1n1 finish starting
}

log() { echo "== $*" | tee -a "$LOG"; }

log "$(date +%T) waiting for m1n1 on $DEV"
wait_dev 240 || { log "m1n1 never appeared (Mac needs a manual power cycle)"; exit 1; }

cd "$PROXY" || exit 1

if [ $CHAINLOAD = 1 ]; then
	log "chainloading patched m1n1"
	timeout 120 $PY tools/chainload.py -r ../build/m1n1.bin >> "$LOG" 2>&1 ||
		{ log "chainload failed"; exit 1; }
	wait_dev 60 || { log "m1n1 did not come back after chainload"; exit 1; }
fi

log "arming watchdog: ${WDT}s"
timeout 60 $PY "$ENV/tools/wdt_arm.py" "$WDT" >> "$LOG" 2>&1 || { log "watchdog arm failed"; exit 1; }

log "$(date +%T) running: $*"
timeout $((WDT + 30)) $PY "$@" < /dev/null >> "$LOG" 2>&1
log "$(date +%T) tool exited ($?)"

# Watchdog reboot (or m1n1's own crash reboot) drops the USB device; wait for it to return.
log "waiting for the Mac to reboot back into m1n1"
i=0
while [ -e $DEV ] && [ $i -lt $((WDT + 30)) ]; do i=$((i + 1)); sleep 1; done
if wait_dev 120; then
	log "$(date +%T) m1n1 is back"
else
	log "m1n1 did not come back (Mac needs a manual power cycle)"
fi

echo "---- log: $LOG"
grep -vE '^TTY> *$|Unable to find alias|ATC tunable|no fuses|iommu phande|is a t8110' "$LOG" |
	grep -E 'TTY>|Exception|Error|error|Preparing to boot|==' | tail -25
