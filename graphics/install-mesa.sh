#!/bin/sh
# Install the desktop Mesa built by build-mesa.sh system over the packaged
# one, on the Mac, and lock the packages so pkg upgrade does not put the
# stock Mesa (which has no asahi driver for FreeBSD) back. The replaced
# files stay as *.pkg-mesa next to the new ones.
# Usage (as root): install-mesa.sh   or, for the RAM-root installer,
#        install-mesa.sh --tarball FILE   (a .tar.xz for mk-pkg-install-mfs.sh's OVERLAY)
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
. "$ROOT/tools/env.sh"
D=$OBJ/mesa-system-dest
[ -d "$D/usr/local" ] || { echo "nothing staged in $D: run build-mesa.sh system" >&2; exit 1; }
if [ "${1:-}" = --tarball ]; then
	tar -cJf "${2:?output file}" --uid 0 --gid 0 -C "$D" usr
	ls -l "$2"
	exit 0
fi
pkg install -y mesa-libs mesa-dri > /dev/null
(cd "$D" && find usr -type f -o -type l) | while read -r f; do
	if [ -f "/$f" ] && [ ! -f "/$f.pkg-mesa" ]; then
		cp -p "/$f" "/$f.pkg-mesa"
	fi
done
(cd "$D" && tar -cf - usr) | (cd / && tar -xpf -)
pkg lock -y -q mesa-libs mesa-dri
echo "== Mesa installed; mesa-libs and mesa-dri are locked"
