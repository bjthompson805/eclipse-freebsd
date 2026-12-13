#!/bin/sh
# Run in macOS, as root (Terminal): sudo sh fetch-macos.sh [VOLUME]
#
# Copies this Mac's macOS system -- what the Apple root (/compat/apple,
# docs/darwin.md) is made of -- onto a volume FreeBSD can read (VOLUME,
# default /Volumes/WOWXFER: a FAT32 partition both systems mount). The
# recovery image the Apple root started from is a BaseSystem: launchd
# boots it as a recovery environment, and it lacks Safari's frameworks.
# This is the installed system instead:
#
#   /System (with the OS and App cryptexes mounted under
#            /System/Cryptexes: the dyld shared cache, Safari and WebKit)
#   /usr (but /usr/local), /bin, /sbin
#   /Applications/Safari.app, if it is there
#
# Never the other volumes (/System/Volumes: Data, Preboot, ...), /Users,
# /Library, /private or /usr/local: nothing of the user's, and the Apple
# root's Data volume comes from /System/Library/Templates/Data as before.
# Nothing on macOS is changed except files written under
# VOLUME/macos-system: a tarball (keeps symlinks, permissions and extended
# attributes, which FAT32 can't), in 3.5 GB parts (FAT32's limit is 4 GB),
# and text files saying what was copied.
set -u
[ "$(id -u)" = 0 ] || { echo "run as root: sudo sh $0" >&2; exit 1; }
V=${1:-/Volumes/WOWXFER}
D=$V/macos-system
mkdir -p "$D" || exit 1
cd "$D" || exit 1
rm -f macos.tar.gz.part-*

sw_vers > sw_vers.txt 2>&1
uname -a > uname.txt 2>&1
ls -la /System/Cryptexes > cryptexes.txt 2>&1
mount > mount.txt 2>&1

P="System usr bin sbin"
[ -e /Applications/Safari.app ] && P="$P Applications/Safari.app"
echo "$P" > paths.txt
echo "Copying /{$P} from $(sw_vers -productVersion) ($(sw_vers -buildVersion))"
echo "into $D -- this takes a while."

# Left out: the other volumes, /usr/local, and every firmlink macOS lists
# in /usr/share/firmlinks (Data-volume directories spliced into the system
# tree, /System/Library/Caches and the downloaded assets among them).  The
# cryptexes under /System/Cryptexes are other file systems too, and are
# wanted.
X=$D/exclude.txt
{
	echo 'System/Volumes'
	echo 'usr/local'
	[ -f /usr/share/firmlinks ] && cut -f1 /usr/share/firmlinks | sed 's|^/||'
} > "$X"
tar -C / -X "$X" -czf - $P 2> tar-errors.txt |
    split -b 3500m - macos.tar.gz.part-
ls -l > listing.txt
du -ch macos.tar.gz.part-* | tail -1 > size.txt
echo "Done: $(cat size.txt) in $D"
echo "Errors (unreadable files, if any) are in tar-errors.txt."
