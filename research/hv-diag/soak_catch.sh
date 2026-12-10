#!/bin/sh
# Usage: BOOT_MFSROOT=/path/to/mfsroot.gz soak_catch.sh [runs-per-cpu-set] [kernel]
# SOAK_CPU_SETS can select a space-separated subset of CPU masks.
set -eu
[ -n "${RUN_LOCKED:-}" ] || { export RUN_LOCKED=1; exec lockf -k /tmp/m1n1-env-mac.lock "$0" "$@"; }
ENV=$HOME/m1n1-env
PROXY=$HOME/code/m1n1/proxyclient
runs=${1:-5}
kernel=${2:?supply the kernel file}
: "${BOOT_MFSROOT:?set BOOT_MFSROOT to the baseline guest image}"
export BOOT_MFSROOT
export M1N1DEVICE=/dev/cuaU0 PYTHONPATH="$PROXY"
export HV_DEVICE_TIMEOUT=${PROXY_TIMEOUT:-60} HV_DEFER_PROXY_CHECK=1
export GPU_ONLY=0 GUEST_SEND= VUART_CMDS=
export STOP_RE="${STOP_RE:-cpu_reset failed|panic: .*|^=== baseline test (passed|failed) ===$}"
batch=$(mktemp -d "$ENV/logs/boot-soak.XXXXXX")
printf 'Batch: %s\nKernel: %s\n' "$batch" "$kernel"
strings "$kernel" | awk '/^FreeBSD .* #[0-9]+ / && !found++'
sha256 "$kernel" "$BOOT_MFSROOT" "$HOME/code/m1n1/build/m1n1.bin"
# Allow USB to settle after the guest cycle, then require a proxy response.
wait_for_proxy() {
	timeout "$HV_DEVICE_TIMEOUT" sh -c '
		while :; do
			if [ -c /dev/cuaU0 ] && timeout 4 "$1" -c "
from m1n1.proxy import M1N1Proxy, UartInterface
M1N1Proxy(UartInterface()).nop()
"; then
				exit 0
			fi
			sleep 1
		done
	' sh "$ENV/bin/python" > "$1" 2>&1
}
wait_for_proxy "$batch/initial-proxy.txt" || { echo "Initial proxy check failed"; exit 1; }
for cpus in ${SOAK_CPU_SETS:-6 0123456789}; do
	for attempt in $(seq "$runs"); do
		run=$batch/cpu-$cpus-$attempt
		status=0
		HV_CPUS=$cpus RETRIES=0 TAIL=1 "$ENV/freebsd/run.sh" "$kernel" > "$run.txt" 2>&1 || status=$?
		log=$(sed -n 's/^== attempt log: //p' "$run.txt")
		if [ -z "$log" ]; then
			echo "Missing attempt identity in $run.txt (status $status)"
			exit 1
		fi
		uart=${log%.txt}-vuart.txt
		efi=no userland=no completion=unseen proxy=failed capture=-
		if [ -f "$uart" ]; then
			if grep -aq 'Booting /EFI' "$uart"; then efi=yes; fi
			if grep -aq '=== baseline userland ===' "$uart"; then userland=yes; fi
			if grep -aq '=== baseline test passed ===' "$uart"; then completion=passed; fi
			if grep -aq '=== baseline test failed ===' "$uart"; then completion=failed; fi
		fi
		if wait_for_proxy "$run-proxy.txt"; then proxy=ok; fi
		if [ "$efi" = no ]; then
			dump=${log%.txt}-conbuf.txt
			base=
			if [ -f "$log" ]; then base=$(awk '/^m1n1 base:/ { base=$3 } END { print base }' "$log"); fi
			capture=error
			if [ "$proxy" != ok ]; then
				echo "Capture unavailable: proxy did not respond" > "$dump"
			elif [ -z "$base" ]; then
				echo "Capture unavailable: no m1n1 base in $log" > "$dump"
			elif timeout 60 "$ENV/bin/python" "$ENV/tools/dump_conbuf.py" "$base" > "$dump" 2>&1; then
				capture=ok
			else
				echo "Console capture failed (status $?)" >> "$dump"
			fi
			capture=$capture:$dump
		fi
		printf 'cpu=%s attempt=%s runner=%s EFI=%s userland=%s test=%s proxy=%s capture=%s HV=%s UART=%s\n' \
			"$cpus" "$attempt" "$status" "$efi" "$userland" "$completion" "$proxy" "$capture" "$log" "$uart" |
			tee -a "$batch/results.txt"
		[ "$proxy" = ok ] || exit 1
	done
done
