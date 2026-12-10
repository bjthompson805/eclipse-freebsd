#!/bin/sh
# stall_watch.sh <secs> [vuart-regex]: background helper for HV runs. Once the newest HV log stops
# growing for <secs> right after "Entering guest secondary" - or, with a regex, once the newest
# vuart (guest console) log stops growing for <secs> with its last line matching it - Ctrl-C the
# hypervisor so its shell runs HV_STDIN (e.g. freebsd/hv_stall.stdin dumps all CPUs' guest
# contexts). Exits when the run ends.
ENV=$HOME/m1n1-env
T0=$(date +%s)
sleep 20
L=$(ls -t $ENV/logs/uboot-query-*.txt | grep -v vuart | head -1)
RE=${2:-}
[ -n "$RE" ] && W=${L%.txt}-vuart.txt
last=-1; still=0
while pgrep -f tools/run_guest.py > /dev/null; do
	if [ -n "$RE" ]; then
		sz=$(stat -f %z "$W" 2>/dev/null || echo 0)
	else
		sz=$(stat -f %z "$L")
	fi
	if [ "$sz" = "$last" ]; then still=$((still + 1)); else still=0; last=$sz; fi
	if [ -n "$RE" ] && [ $still -ge "$1" ] &&
	    tr -d '\r' < "$W" | grep -av '^$' | tail -1 | grep -aEq "$RE"; then
		echo "== stall_watch: guest console quiet for ${1}s after /$RE/, SIGINT" >> "$L"
		pkill -INT -f tools/run_guest.py
		exit 0
	fi
	if [ -z "$RE" ] && [ $still -ge "$1" ] && tail -1 "$L" | grep -q "Entering guest secondary"; then
		echo "== stall_watch: no output for ${1}s after guest secondary entry, SIGINT" >> "$L"
		pkill -INT -f tools/run_guest.py
		exit 0
	fi
	sleep 1
done
