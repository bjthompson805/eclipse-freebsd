#!/bin/sh
# Run a U-Boot command line under the hypervisor (via DT /config/bootcmd) and print its output.
# Usage: [EXTRA=payload-piece] uboot_query.sh '<u-boot commands>' [base.dtb] [u-boot-nodtb.bin]
#   EXTRA (e.g. a gzipped m1n1_initramfs) is placed between the DTB and U-Boot.
#   HV_LOG optionally sets the hypervisor log path. The UART log uses the same stem.
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
. "$ROOT/tools/env.sh"
CMDS=$1
# t8142-j815-vuart.dtb: the J815 DT with stdout on the hypervisor's virtual UART.
BASE=${2:-${HV_DTB:-$ROOT/tools/hv/dtb/t8142-j815-vuart.dtb}}
UBOOT_BIN=${3:-$OBJ/u-boot-normal/u-boot-nodtb.bin}
DTB=$HV/query.dtb
cp "$BASE" "$DTB" || exit $?
/usr/local/bin/fdtput -c "$DTB" /config 2>/dev/null
/usr/local/bin/fdtput -t s "$DTB" /config bootdelay 0 || exit $?
/usr/local/bin/fdtput -t s "$DTB" /config bootcmd "echo QUERY-START; $CMDS; echo QUERY-END; reset" || exit $?
cat $M1N1/build/m1n1.bin "$DTB" ${EXTRA:-} "$UBOOT_BIN" > $HV/payload-query.bin || exit $?
START=$(date +%s)
LOG=${HV_LOG:-$LOGS/uboot-query-$(date +%Y%m%d-%H%M%S)-$$.txt}
V=${LOG%.txt}-vuart.txt
status=0
HV_LOG="$LOG" HV_WDT=${HV_WDT:-120} sh $ROOT/tools/hv/hvtest.sh uboot-query -C ${HV_CPUS:-0123456789} -r $HV/payload-query.bin > /dev/null || status=$?
if [ ! -f "$V" ]; then
	echo "== no UART log at $V; hypervisor log $LOG" >&2
	[ "$status" -ne 0 ] || status=1
	exit "$status"
fi
echo "== run took $(( $(date +%s) - START )) s; log $V"
tr -d '\r' < "$V" | grep -av '^$' | sed -n '/^QUERY-START/,/^QUERY-END/p' | cat -v
exit "$status"
