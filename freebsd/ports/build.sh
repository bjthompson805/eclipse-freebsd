#!/bin/sh
# Build and install the M5-patched ports on the Mac. /usr/ports is a git
# checkout of the m5 branch of github.com/bjthompson805/freebsd-ports (a fork
# of freebsd-ports main whose ports carry files/patch-m5).
# Usage (on the Mac): sh build-m5-ports.sh [origin...]   default: aquamarine hyprland
# Update from upstream: rebase m5 onto freebsd-ports main (on the host, in
# ~/code/freebsd-ports), push, then here: git -C /usr/ports pull; rerun.
set -eu
[ $# -gt 0 ] || set -- x11-toolkits/aquamarine x11-wm/hyprland
for o in "$@"; do
	d=/usr/ports/$o
	# Build dependencies come from packages, never from ports, and only the
	# missing ones: installed ones may be locked (our Mesa).
	deps=$({ make -C "$d" build-depends-list; make -C "$d" run-depends-list; } |
	    sed 's|^/usr/ports/||' | grep -v "^$o\$" | sort -u)
	missing=$(for p in $deps; do pkg info -e -O "$p" || echo "$p"; done)
	[ -z "$missing" ] || sudo pkg install -y -q $missing
	sudo pkg unlock -y -q "$(make -C "$d" -V PKGBASE)" 2>/dev/null || :
	make -C "$d" BATCH=yes WRKDIRPREFIX=/var/tmp/m5-ports clean
	make -C "$d" BATCH=yes WRKDIRPREFIX=/var/tmp/m5-ports package
	sudo pkg install -y -f "$(ls -t /var/tmp/m5-ports$d/work/pkg/*.pkg | head -1)"
	# pkg upgrade must not replace it with the unpatched package.
	sudo pkg lock -y -q "$(make -C "$d" -V PKGBASE)"
done
