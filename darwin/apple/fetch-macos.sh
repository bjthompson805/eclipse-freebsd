#!/bin/sh
# Run in macOS, as root (Terminal): sudo sh fetch-macos.sh [VOLUME]
#
# Copies this Mac's macOS system -- what the Apple root (/compat/apple,
# docs/darwin.md) is made of -- onto a volume FreeBSD can read (VOLUME,
# default the one this script is on: the transfer partition, a FAT32
# partition both systems mount). prepare-transfer.sh runs this. The
# recovery image the Apple root started from is a BaseSystem: launchd
# boots it as a recovery environment, and it lacks Safari's frameworks.
# This is the installed system instead:
#
#   macos.tar.gz      /System, /usr (but /usr/local), /bin, /sbin
#   cryptexes.tar.gz  the OS and App cryptexes, OS/ and App/ as grafted
#                     under /System/Volumes/Preboot/Cryptexes (what the
#                     /System/Cryptexes symlinks point at): the dyld shared
#                     cache, WebKit, Safari
#   safari.tar.gz     /Applications/Safari.app, if it is there
#
# Never the other volumes (/System/Volumes: Data, Preboot, ...) but those
# two cryptexes, nor /Users, /Library, /private or /usr/local: nothing of
# the user's, and the Apple root's Data volume comes from
# /System/Library/Templates/Data as before. Nothing on macOS is changed
# except files written under VOLUME/macos-system: tarballs (they keep
# symlinks, permissions and extended attributes, which FAT32 can't), in
# 3.5 GB parts (FAT32's limit is 4 GB), and text files saying what was
# copied.
set -u
[ "$(id -u)" = 0 ] || { echo "run as root: sudo sh $0" >&2; exit 1; }
V=${1:-$(cd "$(dirname "$0")" && pwd)}
D=$V/macos-system
mkdir -p "$D" || exit 1
cd "$D" || exit 1
rm -f macos.tar.gz.part-* cryptexes.tar.gz.part-* safari.tar.gz.part-*

C=/System/Volumes/Preboot/Cryptexes
sw_vers > sw_vers.txt 2>&1
ls -la /System/Cryptexes "$C" > cryptexes.txt 2>&1
ls -la /Applications/Safari.app > safari.txt 2>&1
mount > mount.txt 2>&1

P="System usr bin sbin"
echo "$P" > paths.txt
echo "Copying /{$P}, the OS and App cryptexes and Safari.app from"
echo "macOS $(sw_vers -productVersion) ($(sw_vers -buildVersion)) into $D"
echo "-- this takes a while."

# Left out: the other volumes, /usr/local, and every firmlink macOS lists
# in /usr/share/firmlinks (Data-volume directories spliced into the system
# tree, /System/Library/Caches and the downloaded assets among them).
# Every pattern is anchored (a leading ^): tar matches an exclusion
# anywhere in a path otherwise, and the firmlink "Library" took all of
# System/Library with it.
X=$D/exclude.txt
{
	echo '^System/Volumes'
	echo '^usr/local'
	[ -f /usr/share/firmlinks ] && cut -f1 /usr/share/firmlinks | sed 's|^/|^|'
} > "$X"
tar -C / -X "$X" -czf - $P 2> tar-errors.txt |
    split -b 3500m - macos.tar.gz.part-
tar -C "$C" -czf - OS App 2>> tar-errors.txt |
    split -b 3500m - cryptexes.tar.gz.part-
# /Applications is a firmlink (left out above); Safari.app alone, as it is
if [ -e /Applications/Safari.app ] || [ -L /Applications/Safari.app ]; then
	tar -C / -czf - Applications/Safari.app 2>> tar-errors.txt |
	    split -b 3500m - safari.tar.gz.part-
fi
ls -l > listing.txt
du -ch *.tar.gz.part-* | tail -1 > size.txt
echo "Done: $(cat size.txt) in $D"
echo "Errors (unreadable files, if any) are in tar-errors.txt."
