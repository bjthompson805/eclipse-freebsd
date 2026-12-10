#!/bin/sh
# Build and install the ports Eclipse FreeBSD patches, on the Mac. Each
# directory here is a complete port (Makefile, distinfo, files/patch-m5)
# that replaces the one in the FreeBSD ports tree ($PORTSDIR, default
# /usr/ports), which supplies the framework and the dependencies.
# Usage (on the Mac): sh freebsd/ports/build.sh [origin...]
#   default: graphics/libdrm x11/libinput x11-toolkits/aquamarine x11-wm/hyprland
set -eu
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
. "$ROOT/tools/env.sh"
PORTSDIR=${PORTSDIR:-/usr/ports}
export PORTSDIR
[ $# -gt 0 ] || set -- graphics/libdrm x11/libinput x11-toolkits/aquamarine x11-wm/hyprland
for o in "$@"; do
	d=$PORTS_OVERLAY/$o
	# Build dependencies come from packages, never from ports, and only the
	# missing ones: installed ones may be locked (our Mesa).
	deps=$({ make -C "$d" build-depends-list; make -C "$d" run-depends-list; } |
	    sed "s|^$PORTSDIR/||" | grep -v "^$o\$" | sort -u)
	missing=$(for p in $deps; do pkg info -e -O "$p" || echo "$p"; done)
	[ -z "$missing" ] || sudo pkg install -y -q $missing
	sudo pkg unlock -y -q "$(make -C "$d" -V PKGBASE)" 2>/dev/null || :
	make -C "$d" BATCH=yes WRKDIRPREFIX=/var/tmp/m5-ports clean
	make -C "$d" BATCH=yes WRKDIRPREFIX=/var/tmp/m5-ports package
	sudo pkg install -y -f "$(ls -t /var/tmp/m5-ports$d/work/pkg/*.pkg | head -1)"
	# pkg upgrade must not replace it with the unpatched package.
	sudo pkg lock -y -q "$(make -C "$d" -V PKGBASE)"
done
