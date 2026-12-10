#!/bin/sh
# Log the hypervisor vUART with plain cat (raw, no echo via the .init device) and optionally
# type a U-Boot command line at the first "=>" prompt, then "reset" at the next one.
# Usage: [STOP_RE=regex] [GUEST_SEND='pattern|text;pattern|text'] vuart_console.sh <logfile> <secs> [cmdline]
#   GUEST_SEND: once the log matches each pattern (in order), type its text + CR into the guest.
#   STOP_RE: when the log matches, Ctrl-C the hypervisor (its shell then runs HV_STDIN, e.g. p.reboot())
#   and stop — so a panicking kernel ends the run immediately instead of waiting for timeouts.
LOG=$1; SECS=$2; CMD=${3:-}
i=0
while [ ! -e /dev/cuaU1 ]; do
	[ "$i" -lt "$((SECS * 5))" ] || exit 1
	sleep 0.2
	i=$((i + 1))
done
# /dev/cuaU1 is recreated on every reconnect, so set the defaults only once it exists
stty -f /dev/cuaU1.init raw -echo -echoe -echok -echonl clocal -hupcl 2>/dev/null
: > "$LOG"
timeout "$SECS" cat /dev/cuaU1 >> "$LOG" 2>/dev/null &
CAT=$!
sleep 0.2; stty -f /dev/cuaU1 raw -echo -echoe -echok -echonl clocal -hupcl 2>/dev/null
exec 3>/dev/cuaU1 # one long-lived writer fd: reopening per char dropped the input
typeit() { # slowly, one char at a time ("BURST:text" sends text+CR in one write)
	case $1 in BURST:*) printf '%s\r' "${1#BURST:}" >&3; return ;; esac
	printf '%s' "$1" | fold -w1 | while IFS= read -r c || [ -n "$c" ]; do printf '%s' "${c:- }" >&3; sleep 0.03; done
	printf '\r' >&3
}
if [ -n "$CMD" ]; then
	n=0
	until tail -c 64 "$LOG" | grep -aq '=>'; do n=$((n + 1)); [ $n -gt $((SECS * 2)) ] && break; sleep 0.5; done
	sleep 0.5; echo "[sending: $CMD]" >> "$LOG"; typeit "$CMD"
	sleep 2
	n=0
	until tail -c 64 "$LOG" | grep -aq '=>'; do n=$((n + 1)); [ $n -gt 60 ] && break; sleep 0.5; done
	sleep 0.5; echo "[sending: reset]" >> "$LOG"; typeit reset
	sleep 2; kill $CAT 2>/dev/null
fi
if [ -n "${STOP_RE:-}" ]; then
	SENDS=${GUEST_SEND:-}
	while kill -0 $CAT 2>/dev/null; do
		if [ -n "$SENDS" ]; then
			cur=${SENDS%%;*}; pat=${cur%%|*}; txt=${cur#*|}
			if tr -d '\r' < "$LOG" | grep -aEq "$pat"; then
				echo "[sending: $txt]" >> "$LOG"; typeit "$txt"
				[ "$cur" = "$SENDS" ] && SENDS= || SENDS=${SENDS#*;}
			fi
		fi
		if tr -d '\r' < "$LOG" | grep -aEq "$STOP_RE"; then
			sleep 1 # let the last lines arrive
			echo "[vuart_console: matched STOP_RE, interrupting hypervisor]" >> "$LOG"
			pkill -INT -f "tools/run_guest.py"
			sleep 3; kill $CAT 2>/dev/null
			break
		fi
		sleep 0.5
	done
fi
wait $CAT 2>/dev/null
