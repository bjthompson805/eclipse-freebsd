#!/bin/sh
# One FreeBSD-on-M5 test cycle under the hypervisor, ending as soon as the kernel panics/halts/boots.
# Usage: [GPU_ONLY=1] run.sh [kernel]   (default: newest m5 build, else stock 15.1 GENERIC)
# BOOT_FAT_DIR selects an alternate FAT tree and stages a copy before changes.
#   Live kernel console on the emulated UART; cleaned output is printed and saved in logs/.
set -u
# One Mac job at a time: re-exec under an exclusive lock (waits for a running cycle).
[ -n "${RUN_LOCKED:-}" ] || { export RUN_LOCKED=1; exec lockf -k /tmp/eclipse-mac.lock "$0" "$@"; }
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
. "$ROOT/tools/env.sh"
FB=$HV
KERNEL=${1:-}
[ -n "$KERNEL" ] || { [ -f "$KERNEL_FILE" ] && KERNEL=$KERNEL_FILE || KERNEL=$FB/root/boot/kernel/kernel; }
T0=$(date +%s)
try=0
run_id=$(date +%Y%m%d-%H%M%S)-$$
identify_attempt() {
	LOG=$LOGS/uboot-query-$run_id-$try.txt
	V=${LOG%.txt}-vuart.txt
	printf '== attempt log: %s\n' "$LOG"
}
identify_attempt
# Stage optional overrides in a temporary FAT tree.
FAT=${BOOT_FAT_DIR:-$FB/fat}
if [ "${GPU_ONLY:-0}" = 1 ] || [ "${AUDIO:-0}" = 1 ] || [ "${ZFSCHECK:-0}" = 1 ] || [ -n "${BOOT_MFSROOT:-}" ] || [ -n "${BOOT_FAT_DIR:-}" ]; then
	STAGE=$(mktemp -d "${TMPDIR:-/tmp}/m1n1-gpu-fat.XXXXXX") || exit 1
	trap 'rm -rf -- "$STAGE"' EXIT
	trap 'exit 1' HUP INT TERM
	cp -Rp "$FAT" "$STAGE/fat" || exit 1
	FAT=$STAGE/fat
	if [ "${GPU_ONLY:-0}" = 1 ]; then
		printf '\nm1n1.gpu_only="1"\n' >> "$FAT/boot/loader.conf" || exit 1
	fi
	# AUDIO=1: the mfsroot rc loads the audio modules, tests them, and reboots.
	if [ "${AUDIO:-0}" = 1 ]; then
		printf '\nm1n1.audio="1"\n' >> "$FAT/boot/loader.conf" || exit 1
	fi
	# ZFSCHECK=1: the mfsroot rc imports the SSD's pool read-only, reports, and reboots.
	if [ "${ZFSCHECK:-0}" = 1 ]; then
		printf '\nm1n1.zfscheck="1"\n' >> "$FAT/boot/loader.conf" || exit 1
	fi
	if [ -n "${BOOT_MFSROOT:-}" ]; then
		cp "$BOOT_MFSROOT" "$FAT/boot/mfsroot.gz" || exit 1
	fi
fi
# Rebuild the boot image with this kernel.
chmod u+w "$FAT/boot/kernel/kernel" 2>/dev/null
cp "$KERNEL" "$FAT/boot/kernel/kernel" || exit 1
rm -f $FB/disk.img
makefs -t msdos -o fat_type=16,volume_label=FBSDBOOT -s "${BOOT_DISK_SIZE:-48m}" "$FB/disk.img" "$FAT" > /dev/null || exit 1
$PY -I -c '
import struct, gzip, sys
d = open(sys.argv[1], "rb").read()
open(sys.argv[2], "wb").write(gzip.compress(b"m1n1_initramfs" + struct.pack("<I", len(d)) + d, 1))' $FB/disk.img $FB/disk.initramfs.gz || exit 1
echo "== kernel: $KERNEL ($(( $(date +%s) - T0 )) s to build image)"
# Retry runs that die before the EFI loader starts: the Mac sometimes resets as the guest m1n1
# enters its first secondary CPU under the HV (NOTES 2026-11-18). RETRIES=0 disables.
while :; do
	status=0
	HV_LOG="$LOG" EXTRA=$FB/disk.initramfs.gz HV_WDT=${HV_WDT:-150} HV_WDT_ALARM=${HV_WDT_ALARM:-20} HV_STDIN=${HV_STDIN:-$ROOT/tools/hv/hv_reboot.stdin} \
		STOP_RE="${STOP_RE:-cpu_reset failed|panic: .*|Rebooting\.\.\.|login: |Automatic reboot}" \
		sh $ROOT/tools/hv/uboot_query.sh "$(cat $ROOT/boot/boot.cmd)" > /dev/null 2>&1 || status=$?
	# A console-triggered interrupt can stop run_guest after EFI has started.
	[ -f "$V" ] && grep -aq 'Booting /EFI' "$V" && break
	try=$((try + 1))
	if [ "$try" -gt "${RETRIES:-2}" ]; then
		echo "== run died before the EFI loader (query status $status); log $LOG; expected UART log $V" >&2
		[ "$status" -ne 0 ] || status=1
		exit "$status"
	fi
	echo "== run died before the EFI loader (guest m1n1 SMP reset?); retry $try"
	identify_attempt
done
cp "$V" $LOGS/freebsd-last-vuart.txt
echo "== cycle took $(( $(date +%s) - T0 )) s; raw log $V"
$PY -I $ROOT/tools/hv/clean_console.py "$V" 'Booting /EFI' | grep -av '^\s*$' | grep -av '[╔╚╗╝═║]' > $LOGS/freebsd-last.txt
tail -n ${TAIL:-40} $LOGS/freebsd-last.txt
