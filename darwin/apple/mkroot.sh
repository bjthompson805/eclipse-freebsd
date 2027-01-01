#!/bin/sh
# Build the Apple root (docs/darwin.md, "Darling and Apple") from the
# tarballs tools/fetch-firmware-macos-metal.sh (--macos) wrote on a Mac. As
# root:
#   sh darwin/apple/mkroot.sh [-c] TRANSFER [DST]
# (installed as /usr/local/libexec/darwin/apple/mkroot.sh, which
# eclipse-setup-apple-desktop runs; -c only checks that it could)
# TRANSFER is the transfer partition, the FAT32 partition it wrote them to
# in macOS: its device,
# FAT label or mount point (darwin/transfer.sh; it's mounted read-only for
# the copy if it isn't); its macos-system directory (macos, cryptexes and
# safari .tar.gz.part-*, sw_vers.txt) is taken too. darwin/install.sh runs
# this.
# DST, /compat/apple by default, must not exist. The root is built in
# DST.partial and renamed to DST at the end.
#
# The root is the Mac's volumes, each a ZFS dataset in the pool / is on,
# named for DST (zroot/apple for /compat/apple) and for where the Mac
# mounts it, so the host mounts them all where macOS has them:
#   POOL/apple                            DST, the system volume
#   POOL/apple/System/Volumes/Data        DST/System/Volumes/Data, ...
#   (Preboot, VM, Update; the iBoot System Container's iSCPreboot, xarts
#   and Hardware; POOL/apple/System and .../System/Volumes only name them,
#   canmount=off). darwin.ko presents each as its APFS volume (statfs, the
#   registry: darwin_apfs.c), and a mount of a volume, as launchd's
#   boot tasks make them (apfs_boot_util), finds its dataset there. In
#   them:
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
# Nothing else is made here. What macOS makes as it runs (/var/folders,
# caches, logs, databases) its own programs make; when they don't, that is
# a bug in the darwin layer, not something to add here.
set -eu

check=
if [ "${1:-}" = -c ]; then
	check=1
	shift
fi
HERE=$(cd "$(dirname "$0")" && pwd)
DST=${2:-/compat/apple}
[ -n "${1:-}" ] || { echo "usage: $0 [-c] TRANSFER [DST]" >&2; exit 2; }
DARWIN_DIR=$(cd "$HERE/.." && pwd)
. "$DARWIN_DIR/transfer.sh"
transfer_open "$1" || exit 1
trap transfer_close EXIT
if [ -d "$TRANSFER/macos-system" ]; then
	SRC=$TRANSFER/macos-system
else
	SRC=$TRANSFER		# the macos-system directory itself
fi
[ "$(id -u)" = 0 ] || { echo "$0: run as root" >&2; exit 1; }
[ ! -e "$DST" ] || { echo "$0: $DST exists" >&2; exit 1; }
P=$DST.partial
[ ! -e "$P" ] || { echo "$0: $P exists (an earlier run's; remove it)" >&2; exit 1; }
# the datasets: in the pool / is on
rootds=$(zfs list -H -o name / 2> /dev/null) ||
    { echo "$0: / is not on ZFS" >&2; exit 1; }
DS=${rootds%%/*}/$(basename "$DST")
DSP=$DS.partial
for d in "$DS" "$DSP"; do
	! zfs list -H -o name "$d" > /dev/null 2>&1 ||
	    { echo "$0: dataset $d exists (zfs destroy -r it)" >&2; exit 1; }
done
# the volumes macOS mounts under System/Volumes (the System volume is DS)
VOLUMES="Data Preboot VM Update xarts iSCPreboot Hardware"
for t in macos cryptexes safari; do
	ls "$SRC/$t.tar.gz.part-"* > /dev/null 2>&1 ||
	    { echo "$0: no $SRC/$t.tar.gz.part-*" >&2; exit 1; }
done
# The supported versions: the macOS-side script's list (version:build ...).
fetch=$DARWIN_DIR/fetch-firmware-macos-metal.sh
[ -f "$fetch" ] || fetch=$DARWIN_DIR/../tools/fetch-firmware-macos-metal.sh
supported=$(sed -n 's/^SUPPORTED="\(.*\)"$/\1/p' "$fetch")
[ -n "$supported" ] || { echo "$0: no list of versions in $fetch" >&2; exit 1; }
v=$(awk '$1 == "ProductVersion:" { v = $2 } $1 == "BuildVersion:" { b = $2 }
    END { print v ":" b }' "$SRC/sw_vers.txt")
case " $supported " in
*" $v "*) ;;
*)
	echo "$0: $SRC is macOS $v, which is not supported. Supported: $supported" >&2
	exit 1
	;;
esac
[ -z "$check" ] || exit 0

# macOS's own metadata stays behind: its file flags, its extended
# attributes (com.apple.rootless and the like) and the AppleDouble "._"
# entries its tar writes them into
untar() {
	tar -xpf - --no-fflags --no-xattrs --exclude '._*' "$@"
}

echo "== the volumes: $DSP"
zfs create -o mountpoint="$P" "$DSP"
zfs create -o canmount=off "$DSP/System"
zfs create -o canmount=off "$DSP/System/Volumes"
for v in $VOLUMES; do
	zfs create "$DSP/System/Volumes/$v"
done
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
		# the macOS copy leaves them out; an empty one is fine
		if [ -L "$a" ] || [ ! -d "$a" ] || [ -n "$(ls -A "$a")" ]; then
			echo "$0: $abs is in the system tarball" >&2
			exit 1
		fi
	fi
	mkdir -p "$a"
	echo "  $abs"
done < "$P/usr/share/firmlinks"

# DSP → DS, mounted at DST (the volumes follow: their mountpoints are
# inherited)
zfs rename "$DSP" "$DS"
zfs set mountpoint="$DST" "$DS"
rmdir "$P" 2> /dev/null || true
echo "== $DST: $(du -sh "$DST" | cut -f1)"

# Apple's FairPlay driver, out of that macOS's kernel, for
# darwin-fairplay-host (darwin/fairplay). Only iCloud needs it.
F=/var/db/darwin-fairplay
X=$DARWIN_DIR/darwin-fairplay-host
[ -x "$X" ] || X=$DARWIN_DIR/fairplay/darwin-fairplay-host
if [ -f "$SRC/kernel.gz" ] && [ -x "$X" ]; then
	echo "== the FairPlay driver, for iCloud: $F"
	rm -rf "$F.new"
	mkdir -m 700 "$F.new"
	if gzip -dc "$SRC/kernel.gz" > "$F.new/kernel" &&
	    "$X" -x "$F.new/kernel" "$F.new"; then
		# its version line, for rc.d/darwin's apple_version
		strings -a "$F.new/kernel" |
		    sed -n 's/^.*\(Darwin Kernel Version .*\)$/\1/p' |
		    head -1 > "$F.new/kernel-version"
		rm -f "$F.new/kernel"
		rm -rf "$F"
		mv "$F.new" "$F"
	else
		rm -rf "$F.new"
		echo "$0: no FairPlay driver: signing in to iCloud won't work" >&2
	fi
else
	echo "$0: no $SRC/kernel.gz or darwin-fairplay-host:" \
	    "signing in to iCloud won't work" >&2
fi
[ -z "${ECLIPSE_SETUP:-}" ] || exit 0	# eclipse-setup-apple-desktop does that
[ "$DST" = /compat/apple ] || r=" darwin_apple_root=$DST"
echo "Start it with: sysrc darwin_apple_enable=YES${r:-};" \
    "service darwin apple_start"
