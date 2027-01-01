#!/bin/sh
# Checks that the guides name the macOS versions that are supported: the list
# is SUPPORTED in tools/fetch-firmware-macos-metal.sh. Prints what differs and
# fails. mkrelease.sh and tools/pkg/base.sh run it, so that neither a download
# nor a package goes out with two lists.
#
# Usage: sh tools/check-versions.sh
set -eu
cd "$(dirname "$0")/.."
list=$(sed -n 's/^SUPPORTED="\(.*\)"$/\1/p' tools/fetch-firmware-macos-metal.sh)
[ -n "$list" ] || { echo "no SUPPORTED in tools/fetch-firmware-macos-metal.sh" >&2; exit 1; }
list=$(echo "$list" | tr ' ' '\n' | sort)
newest=$(sed -n 's/^SUPPORTED="\(.* \)*\([^ :]*\):[^ ]*"$/\2/p' tools/fetch-firmware-macos-metal.sh)
rc=0
same() {	# FILE WHAT-IT-SAYS WHAT-IT-SHOULD
	[ "$2" = "$3" ] && return
	echo "$1 says $(echo "$2" | tr '\n' ' '); supported: $(echo "$3" | tr '\n' ' ')" >&2
	rc=1
}

# The tables: "| 27.2.1 | 26B131 |" and "  27.2.1    26B131".
same docs/install.md "$(sed -n 's/^| \([0-9.]*\) | \([0-9A-Za-z]*\) |$/\1:\2/p' \
    docs/install.md | sort)" "$list"
same tools/installer/README.txt "$(sed -n \
    's/^  \([0-9][0-9]*\.[0-9.]*\)  *\([0-9][0-9]*[A-Z][0-9a-z]*\)$/\1:\2/p' \
    tools/installer/README.txt | sort)" "$list"
# The command that downloads it: the newest.
for f in docs/install.md tools/installer/README.txt; do
	same "$f (softwareupdate)" \
	    "$(sed -n 's/.*--full-installer-version \([0-9.]*\).*/\1/p' "$f" | sort -u)" \
	    "$newest"
done
exit $rc
