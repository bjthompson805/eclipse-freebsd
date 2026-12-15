#!/bin/sh
# Run in macOS, in Terminal:  sudo sh /Volumes/<name>/prepare-transfer.sh
#
# Prepares the transfer partition, the FAT32 partition macOS and FreeBSD
# both mount (the volume this script is on), for Eclipse FreeBSD's Darwin
# install (darwin/setup.sh in FreeBSD). What each machine's Darwin roots
# need from its Mac, and the only thing that differs from one machine to
# the next, is copied onto it:
#
#   macos-system/     this Mac's macOS (fetch-macos.sh): the Apple root,
#                     /compat/apple
#   metal-toolchain/  Xcode's Metal compiler (fetch-metal-toolchain.sh),
#                     which the Darling root (/compat/darling) runs for
#                     -newLibraryWithSource:. Optional: it needs Xcode (or
#                     its Metal toolchain component), and programs that
#                     ship compiled .metallib files don't use it.
#   prepared.txt      what was copied, from which macOS, and when
#
# FreeBSD's darwin/setup.sh (or darwin/install.sh) puts this script and the
# two it runs on the partition when it isn't prepared yet. Nothing on macOS
# is changed; only files on the partition are written. It takes a while:
# about 15 GB, in parts of 3.5 GB (FAT32's file size limit is 4 GB).
set -u
[ "$(id -u)" = 0 ] || { echo "run as root: sudo sh $0" >&2; exit 1; }
V=$(cd "$(dirname "$0")" && pwd)
for s in fetch-macos.sh fetch-metal-toolchain.sh; do
	[ -f "$V/$s" ] || { echo "$0: $V/$s is missing" >&2; exit 1; }
done
echo "== Preparing $V for Eclipse FreeBSD's Darwin install"
free=$(df -k "$V" | awk 'NR == 2 { print int($4 / 1048576) }')
echo "   $free GB free; about 15 GB is needed (earlier copies are replaced)"

echo "== macOS (the Apple root)"
sh "$V/fetch-macos.sh" "$V" || { echo "$0: copying macOS failed" >&2; exit 1; }

echo "== Xcode's Metal compiler (optional)"
# as the logged-in user, whose Xcode setup xcrun finds
if [ -n "${SUDO_USER:-}" ]; then
	sudo -u "$SUDO_USER" sh "$V/fetch-metal-toolchain.sh" "$V"
else
	sh "$V/fetch-metal-toolchain.sh" "$V"
fi
metal=$?
[ $metal = 0 ] || echo "   (no Metal compiler copied: the install goes on without it)"

{
	echo "prepared: $(date -u '+%Y-%m-%dT%H:%M:%SZ')"
	sw_vers
	echo "macos-system: $(cat "$V/macos-system/size.txt" 2>/dev/null)"
	if [ $metal = 0 ]; then
		echo "metal-toolchain: $(cat "$V/metal-toolchain/toolchain-size.txt")"
	else
		echo "metal-toolchain: none"
	fi
} > "$V/prepared.txt"
cat "$V/prepared.txt"
echo "== Done. In FreeBSD, run: sh darwin/setup.sh $(basename "$V")"
