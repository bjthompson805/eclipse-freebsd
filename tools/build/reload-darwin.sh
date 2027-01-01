#!/bin/sh
# Load the darwin.ko (and mach.ko, when it changed) that kbuild.sh built
# (MODULES=1) into the running kernel, without a restart. Run as root, in a
# FreeBSD terminal, with every macOS program closed, Claude Code too:
#
#   sudo sh tools/build/reload-darwin.sh [-n]
#
# -n only checks whether it could. It stops the darwin service (Darling's
# launchd, the Apple jail), swaps the modules and starts the service again.
# When the new module doesn't load, the old one is loaded back. The modules
# are loaded from copies in obj/reload/, as the next build overwrites its own.
#
# The change lasts until the next restart, which loads the modules of
# /boot/kernel.N again: install-kernel.sh is what makes it stay.
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
. "$ROOT/tools/env.sh"
LOG=$LOGS/reload-darwin.txt

say() { echo "== $*"; echo "$(date '+%F %T') $*" >> "$LOG"; }
die() { echo "reload-darwin: $*" >&2; echo "$(date '+%F %T') failed: $*" >> "$LOG"; exit 1; }

dry=
[ "${1:-}" != -n ] || dry=1
[ "$(id -u)" = 0 ] || die "run it as root: sudo sh $0"

built() { echo "$KOBJ/modules$SRC/sys/modules/$1/$1.ko"; }
# the file a loaded module came from; the running kernel's own if that was
# the build's, which may be a newer one by now
loaded()
{
	f=$(kldstat -v -n "$1.ko" 2>/dev/null | sed -n "s/.*$1\.ko (\(.*\))\$/\1/p" | head -1)
	[ "$f" != "$(built "$1")" ] || f=$(dirname "$(sysctl -n kern.bootfile)")/$1.ko
	echo "$f"
}
# Darwin programs running outside the Apple jail: "pid ppid name".  (Their
# emul is two words, "Darwin Mach-O64".)
darwin_procs()
{
	ps -ax -o pid= -o ppid= -o jid= -o emul= -o comm= |
	    awk '$3 == 0 && $4 == "Darwin" { print $1, $2, $6 }'
}

for m in mach darwin; do
	[ -s "$(built $m)" ] || die "$(built $m) is missing: run MODULES=1 sh tools/build/kbuild.sh"
done
# modules only fit the kernel they were built with
cmp -s "$KERNEL_FILE" "$(sysctl -n kern.bootfile)" ||
	die "the running kernel ($(sysctl -n kern.bootfile)) isn't the one these modules were built with"
old_mach=$(loaded mach)
old_darwin=$(loaded darwin)
[ -n "$old_mach" ] && [ -n "$old_darwin" ] || die "mach.ko and darwin.ko aren't both loaded"
mach=
cmp -s "$(built mach)" "$old_mach" || mach=1
if [ -z "$mach" ] && cmp -s "$(built darwin)" "$old_darwin"; then
	say "the loaded modules are already these"
	exit 0
fi

# What the service doesn't stop has to be closed first. Its own programs are
# launchd's children, darwin-clipboard-host and darwin-display-host.  (The
# kernel keeps 19 characters of a program's name.)
clip=darwin-clipboard-ho
lpid=$(cat /var/run/darling-launchd.pid 2>/dev/null || echo 0)
[ -n "$(darwin_procs)" ] || [ "$lpid" = 0 ] ||
	die "can't list the Darwin programs"
open=$(darwin_procs | awk -v l="$lpid" -v c="$clip" '$1 != l && $2 != l &&
    $3 != c && $3 != "darwin-display-host" { print $1 }')
if [ -n "$open" ]; then
	echo "These macOS programs are still open. Close them, then run this again:" >&2
	for p in $open; do
		ps -o pid= -o command= -p "$p" | cut -c1-100 >&2
	done
	exit 1
fi
if [ -n "$dry" ]; then
	say "ready: would reload ${mach:+mach.ko and }darwin.ko"
	exit 0
fi
if jls -j apple > /dev/null 2>&1; then
	printf "The macOS desktop is running. Its programs will be closed without saving. Go on? [y/N] "
	read -r a
	case $a in [yY]*) ;; *) echo "Nothing was changed."; exit 1 ;; esac
fi

new=$ROOT/obj/reload/$(date +%Y%m%d-%H%M%S)
mkdir -p "$new" && cp "$(built mach)" "$(built darwin)" "$new/" ||
	die "can't copy the modules to $new"

say "stopping the darwin service"
service darwin stop
pkill -x "$clip" 2>/dev/null
# from here on the service is started again whatever happens
trap 'service darwin start' EXIT
trap 'exit 1' INT TERM
i=0
while [ -n "$(darwin_procs)" ] || pgrep -q -x 'darwin-display-host|darwin-video-host' ||
    jls -j apple > /dev/null 2>&1; do
	i=$((i + 1))
	if [ $i -gt 20 ]; then
		darwin_procs >&2
		pgrep -l -x 'darwin-display-host|darwin-video-host' >&2
		die "these are still running; the modules weren't touched"
	fi
	sleep 1
done
sync

say "unloading"
kldunload darwin || die "darwin.ko is still in use (see dmesg); nothing was changed"
if [ -n "$mach" ]; then
	if ! kldunload mach; then
		kldload "$old_darwin"
		die "mach.ko is still in use (see dmesg); the old darwin.ko is back"
	fi
	if ! kldload "$new/mach.ko"; then
		kldload "$old_mach" && kldload "$old_darwin"
		die "the new mach.ko doesn't load (see dmesg); the old modules are back"
	fi
fi
if ! kldload "$new/darwin.ko"; then
	if [ -n "$mach" ]; then
		kldunload mach && kldload "$old_mach"
	fi
	kldload "$old_darwin"
	die "the new darwin.ko doesn't load (see dmesg); the old one is back"
fi
say "loaded $(loaded darwin)"
trap - EXIT
service darwin start || die "the darwin service didn't start"
say "done. Claude Code and the macOS desktop can be opened again"
