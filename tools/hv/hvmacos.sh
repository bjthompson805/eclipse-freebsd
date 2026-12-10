#!/bin/sh
# macOS 27 guest under the patched m1n1 HV with the WDT guard and the N1 tracer.
# Usage: [RUN_SECS=2400] [MACOS_RECOVERY_SECS=90] [MACOS_BOOTARGS='-v cpus=1'] hvmacos.sh <name> [extra run_guest args]
set -u
if [ -n "${MACOS_RECOVERY_SECS:-}" ]; then
	case $MACOS_RECOVERY_SECS in
		*[!0-9]*|0) echo "MACOS_RECOVERY_SECS must be between 1 and 178" >&2; exit 2 ;;
	esac
	if ! [ "$MACOS_RECOVERY_SECS" -ge 1 ] || ! [ "$MACOS_RECOVERY_SECS" -le 178 ]; then
		echo "MACOS_RECOVERY_SECS must be between 1 and 178" >&2
		exit 2
	fi
fi
# Share the same lock as tools/hv/run.sh for the entire proxy session.
[ -n "${HVMACOS_LOCKED:-}" ] || { export HVMACOS_LOCKED=1; exec lockf -k /tmp/eclipse-mac.lock "$0" "$@"; }
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
. "$ROOT/tools/env.sh"
NAME=${1:-macos}; [ $# -gt 0 ] && shift
# Keep the CPU topology visible to Exclaves. Use XNU's cpus=1 to avoid
# starting secondary CPUs until SMP guest boot is stable.
[ -z "${HV_CPUS_MAC:-}" ] || set -- -C "$HV_CPUS_MAC" "$@"
# The stub's kernelcache and SPTM/TXM/exclave images, decoded by
# tools/firmware/stub_kc_grab.sh and img4_payload.py: MACOS_FW_DIR holds the
# decoded images (dec/) and MACOS_KC the kernelcache Mach-O.
D=${MACOS_FW_DIR:-$DL/macos27}/dec; K=${MACOS_KC:?set MACOS_KC to the decoded kernelcache}
export PYTHONPATH=$PROXY
export USE_CLANG=1 ARCH=aarch64-none-elf PATH=$TOOLCHAIN_BIN:$PATH
LOG=$LOGS/$NAME-$(date +%Y%m%d-%H%M%S).txt
while [ ! -e "$M1N1DEVICE" ]; do sleep 1; done; sleep 2
cd "$PROXY"
if [ -n "${CHAINLOAD:-}" ]; then	# default: the on-disk m1n1 (patched build loops on guest aborts)
	timeout 120 $PY tools/chainload.py -r ../build/m1n1.bin > "$LOG" 2>&1 || { echo chainload failed; exit 1; }
	while [ ! -e "$M1N1DEVICE" ]; do sleep 1; done; sleep 2
fi
[ -n "${HV_WDT:-}" ] && timeout 60 $PY $ROOT/tools/hv/wdt_arm.py $HV_WDT >> "$LOG" 2>&1
echo "== run_guest macOS 27" >> "$LOG"
timeout ${RUN_SECS:-2400} $PY tools/run_guest.py \
	-m $ROOT/tools/hv/hv_wdt_macos.py ${EXTRA_M:-} ${N1TRACE--m $ROOT/research/hv-trace/hv_trace_n1.py} "$@" \
	--keep-pmu-panic-counter --sptm-mode emulation \
	-p $D/SecurePageTableMonitor.bin -t $D/TrustedExecutionMonitor.bin \
	--exclave-bundle $D/cL4.bin --exclave-trustcache $D/ExclaveOSTrustCache.bin \
	--exclave-integrity-catalog $D/ExclaveOSIntegrityCatalog.bin $K -- "${MACOS_BOOTARGS:--v cpus=1}" \
	< /dev/null >> "$LOG" 2>&1
status=$?
printf '\n== exit %s\n' "$status" >> "$LOG"
echo "log: $LOG"
exit "$status"
