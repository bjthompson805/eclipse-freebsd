#!/bin/sh
# One iteration: rebuild and reload mach.ko and darwin.ko, run a Mach-O test
# program through dyld, and show what it hit (unimplemented calls by name,
# faults with pc/lr from darwin-fault.d).
# Usage: dyldrun.sh [program [args]]   (default: ./hello)
cd "$(dirname "$0")"
ROOT=$(cd ../.. && pwd)
. "$ROOT/tools/env.sh"
T=$SRC
NAMES=../darwin_syscalls.txt
# Against the kernel build (tools/build/kbuild.sh), natively on the Mac.
for m in mach darwin; do
	make -s -j$(sysctl -n hw.ncpu) -C $T/sys/modules/$m SRCTOP=$T SYSDIR=$T/sys \
		KERNBUILDDIR=$KOBJ \
		MAKEOBJDIRPREFIX=$OBJ/darwin-mod 2>&1 | grep -E 'error' && exit 1
done
MACH=$(find $OBJ/darwin-mod -name mach.ko | head -1)
KO=$(find $OBJ/darwin-mod -name darwin.ko | head -1)
sync
# The darwin service's launchd holds Mach state: stop it for the reload and
# start it again at the end if it was running.
RESTART=
if service darwin status > /dev/null 2>&1; then
	sudo service darwin stop > /dev/null && RESTART=1
fi
# darwin.ko depends on mach.ko: unload it first, load mach.ko first.
kldstat -q -m darwin && { sudo kldunload darwin || exit 1; }
kldstat -q -m mach && { sudo kldunload mach || exit 1; }
sudo kldload "$MACH" || exit 1
sudo kldload "$KO" || exit 1
# /dev/ptmx (Darwin's posix_openpt opens it) comes from FreeBSD's pty.ko.
kldstat -q -m pty || sudo kldload pty
sudo sysctl -q compat.darwin.nodyld=0 compat.darwin.debug=1 >/dev/null
kldstat -q -m dtraceall || kldstat -q -n fbt.ko || sudo kldload fbt
sudo dmesg -c >/dev/null
sudo dtrace -qs "$ROOT/tools/dtrace/darwin-fault.d" -o /tmp/darwin-fault.$$ >/dev/null 2>&1 &
DT=$!
sleep 2
[ $# -eq 0 ] && set -- ./hello
timeout 20 "$@"
echo "== exit $?"
sleep 1
sudo kill $DT 2>/dev/null; wait $DT 2>/dev/null
echo "== faults"; cat /tmp/darwin-fault.$$ 2>/dev/null; sudo rm -f /tmp/darwin-fault.$$
echo "== dmesg"
sudo dmesg | grep -E 'darwin|exited on signal' | while read -r line; do
	n=$(echo "$line" | sed -n 's/.*unimplemented syscall \([0-9-]*\).*/\1/p')
	if [ -n "$n" ]; then
		echo "$line ($(awk -v n=$n '$1==n{print $2}' $NAMES))"
	else
		echo "$line"
	fi
done | tail -25
[ -z "$RESTART" ] || sudo service darwin start > /dev/null
