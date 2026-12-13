#!/bin/sh
# Mount or unmount the Apple root's firmlinks (as root):
#   sh darwin/apple/firmlinks.sh mount|unmount [ROOT]    (/compat/apple)
#
# macOS's firmlinks (its usr/share/firmlinks) make a directory of the
# sealed system volume show the Data volume's copy: /Library is
# /System/Volumes/Data/Library, and /Library/.. is still /. A nullfs mount
# of the Data volume's directory on the system's empty one behaves the same,
# so each entry whose Data path exists is mounted that way (mkroot.sh makes
# the empty directories). A symlink would not do: a link leaving its tree
# with "..", as /Applications/Safari.app -> ../System/Cryptexes/..., would
# resolve inside the Data volume.
#
# Mounting skips what is mounted already and any anchor that is not a plain
# directory (a root made before mkroot.sh used symlinks there).
set -eu
cmd=${1:-}
A=${2:-/compat/apple}
F=$A/usr/share/firmlinks
D=$A/System/Volumes/Data

case $cmd in
mount|unmount) ;;
*) echo "usage: $0 mount|unmount [ROOT]" >&2; exit 2 ;;
esac
[ -f "$F" ] || { echo "$0: no $F" >&2; exit 1; }

# whether a nullfs file system is mounted on $1
mounted() {
	mount -t nullfs | grep -q " on $1 (nullfs"
}

rc=0
while IFS='	' read -r abs rel || [ -n "$abs" ]; do
	[ -n "$abs" ] && [ -n "$rel" ] || continue
	t=$A$abs
	case $cmd in
	mount)
		[ -d "$D/$rel" ] || continue	# not on this Mac (AppleInternal)
		mounted "$t" && continue
		if [ -L "$t" ] || [ ! -d "$t" ]; then
			echo "$0: $t is not a directory; not mounted" >&2
			rc=1
			continue
		fi
		mount -t nullfs "$D/$rel" "$t" || rc=1
		;;
	unmount)
		if mounted "$t"; then
			umount "$t" || rc=1
		fi
		;;
	esac
done < "$F"
exit $rc
