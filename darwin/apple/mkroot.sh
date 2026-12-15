#!/bin/sh
# Build the Apple root (docs/darwin.md, "Darling and Apple") from the
# tarballs fetch-macos.sh wrote on a Mac. As root:
#   sh darwin/apple/mkroot.sh TRANSFER [DST]
# TRANSFER is the transfer partition, the FAT32 partition
# prepare-transfer.sh (fetch-macos.sh) wrote them to in macOS: its device,
# FAT label or mount point (darwin/transfer.sh; it's mounted read-only for
# the copy if it isn't); its macos-system directory (macos, cryptexes and
# safari .tar.gz.part-*, sw_vers.txt) is taken too. darwin/install.sh runs
# this.
# DST, /compat/apple by default, must not exist. The root is built in
# DST.partial and renamed to DST at the end.
#
# The root is the Mac's volumes, laid out as macOS shows them:
# - the sealed system volume (System, usr, bin, sbin) at the root, with
#   its links etc, tmp and var to private/;
# - the OS and App cryptexes in System/Volumes/Preboot/Cryptexes, where
#   the system's System/Cryptexes/{OS,App} links point;
# - the Data volume, System/Volumes/Data, from the system's
#   System/Library/Templates/Data, as macOS's installer makes a new one,
#   and the Mac's /Applications/Safari.app link in it;
# - for each firmlink (the system's usr/share/firmlinks) whose Data path
#   exists, its empty directory on the system volume: the darwin service
#   (system/rc.d/darwin) mounts the Data path there when it starts the
#   Apple jail;
# - dev, the jail's devfs mount point.
#
# One file is not the Mac's: the Data volume's
# Library/Filesystems/zfs.fs/Contents/Resources/mount_zfs (mount_zfs here).
# The root is a directory on ZFS, and launchd's mount-phase boot tasks run
# the root file system's mount helper; without one mount-phase-2 fails
# (exit 72) and launchd panics.
#
# Nothing else is made here. What macOS makes as it runs (/var/folders,
# caches, logs, databases) its own programs make; when they don't, that is
# a bug in the darwin layer, not something to add here.
set -eu

# darwin.ko reports this macOS (darwin_sysctl.c: kern.osproductversion,
# kern.osversion); another version's binaries would be told the wrong one
VERSION=27.2.1
BUILD=26B131

HERE=$(cd "$(dirname "$0")" && pwd)
DST=${2:-/compat/apple}
[ -n "${1:-}" ] || { echo "usage: $0 TRANSFER [DST]" >&2; exit 2; }
DARWIN_DIR=$(cd "$HERE/.." && pwd)
. "$DARWIN_DIR/transfer.sh"
transfer_open "$1" || exit 1
trap transfer_close EXIT
if [ -d "$TRANSFER/macos-system" ]; then
	SRC=$TRANSFER/macos-system
else
	SRC=$TRANSFER		# fetch-macos.sh's directory itself
fi
[ "$(id -u)" = 0 ] || { echo "$0: run as root" >&2; exit 1; }
[ ! -e "$DST" ] || { echo "$0: $DST exists" >&2; exit 1; }
P=$DST.partial
[ ! -e "$P" ] || { echo "$0: $P exists (an earlier run's; remove it)" >&2; exit 1; }
for t in macos cryptexes safari; do
	ls "$SRC/$t.tar.gz.part-"* > /dev/null 2>&1 ||
	    { echo "$0: no $SRC/$t.tar.gz.part-*" >&2; exit 1; }
done
if ! grep -q "ProductVersion:[[:space:]]*$VERSION\$" "$SRC/sw_vers.txt" ||
    ! grep -q "BuildVersion:[[:space:]]*$BUILD\$" "$SRC/sw_vers.txt"; then
	echo "$0: $SRC is not macOS $VERSION ($BUILD):" >&2
	cat "$SRC/sw_vers.txt" >&2
	exit 1
fi

# macOS's own metadata stays behind: its file flags, its extended
# attributes (com.apple.rootless and the like) and the AppleDouble "._"
# entries its tar writes them into
untar() {
	tar -xpf - --no-fflags --no-xattrs --exclude '._*' "$@"
}

mkdir -p "$P"
echo "== the system volume"
cat "$SRC"/macos.tar.gz.part-* | untar -z -C "$P"
ln -s private/etc "$P/etc"
ln -s private/tmp "$P/tmp"
ln -s private/var "$P/var"
mkdir -p "$P/dev"

echo "== the cryptexes"
C=$P/System/Volumes/Preboot/Cryptexes
mkdir -p "$C"
cat "$SRC"/cryptexes.tar.gz.part-* | untar -z -C "$C"

echo "== the Data volume, from its template"
D=$P/System/Volumes/Data
T=$P/System/Library/Templates/Data
mkdir -p "$D"
(cd "$T" && tar -cf - .) | untar -C "$D"
cat "$SRC"/safari.tar.gz.part-* | untar -z -C "$D"

echo "== the firmlinks' directories"
while IFS='	' read -r abs rel || [ -n "$abs" ]; do
	[ -n "$abs" ] && [ -n "$rel" ] || continue
	[ -d "$D/$rel" ] || continue
	a=$P$abs
	if [ -e "$a" ] || [ -L "$a" ]; then
		# fetch-macos.sh leaves them out; an empty one is fine
		if [ -L "$a" ] || [ ! -d "$a" ] || [ -n "$(ls -A "$a")" ]; then
			echo "$0: $abs is in the system tarball" >&2
			exit 1
		fi
	fi
	mkdir -p "$a"
	echo "  $abs"
done < "$P/usr/share/firmlinks"

echo "== mount_zfs"
install -d -o root -g wheel -m 755 \
    "$D/Library/Filesystems/zfs.fs/Contents/Resources"
install -o root -g wheel -m 555 "$HERE/mount_zfs" \
    "$D/Library/Filesystems/zfs.fs/Contents/Resources/mount_zfs"

mv "$P" "$DST"
echo "== $DST: $(du -sh "$DST" | cut -f1)"
[ "$DST" = /compat/apple ] || r=" darwin_apple_root=$DST"
echo "Start it with: sysrc darwin_apple_enable=YES${r:-};" \
    "service darwin apple_start"
