#!/bin/sh
# Runs bulktest in a fresh nullfs mount (as the Apple root's firmlinks
# are), then unmounts it: an unmount refused as busy means a directory
# vnode was released more often than referenced.  getattrlistbulk's entry
# lookups once dropped one of the listed directory's references each
# (namei consumes the starting directory's); the count went below zero,
# and on the Apple root's nullfs firmlinks the vnode was freed in use (a
# kernel panic in nullfs, 2026-12-13).  Build bulktest first: sh
# semtest.sh bulktest.
cd "$(dirname "$0")"
L=$(mktemp -d /tmp/bulkmount.lower.XXXXXX)
U=$(mktemp -d /tmp/bulkmount.upper.XXXXXX)
chmod 777 "$L"
rc=0
sudo mount -t nullfs "$L" "$U" || exit 1
./bulktest "$U" || rc=1
sudo rm -rf "$U"/bulktest.*
if sudo umount "$U"; then
	echo "ok: the nullfs mount unmounts after getattrlistbulk"
else
	echo "FAIL: the nullfs mount is busy after getattrlistbulk"
	sudo umount -f "$U"
	rc=1
fi
rmdir "$U" "$L"
exit $rc
