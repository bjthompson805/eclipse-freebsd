#!/bin/sh
# Refresh the MFS userland from a world built from freebsd/src (tools/build/world.sh: installworld
# -DNO_ROOT into $1, default $OBJ/world) instead of base.txz: /rescue wholesale, and every file mfs/
# already has under usr/bin usr/sbin lib usr/lib libexec. Was needed for 16K kernel pages (base.txz's
# libc has jemalloc built for 4K pages); the M5 kernel now uses 4K pages. Then mkmfs.sh.
set -e
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
. "$ROOT/tools/env.sh"
W=${1:-$OBJ/world}
FB=$HV
[ -x "$W/rescue/sh" ] || { echo "no world at $W" >&2; exit 1; }
rm -rf $FB/mfs/rescue
(cd $W && tar cf - rescue) | (cd $FB/mfs && tar xpf -)	# keeps the crunch hard links
n=0; miss=0
for d in usr/bin usr/sbin lib usr/lib libexec; do
	[ -d $FB/mfs/$d ] || continue
	for f in $(cd $FB/mfs/$d && find . -type f -o -type l); do
		src="$W/$d/$f"
		# mfs-extras.sh put bin/ and sbin/ tools under usr/ (mfs/bin is rescue)
		[ -e "$src" ] || src="$W/${d#usr/}/$f"
		if [ -e "$src" ]; then
			rm -f "$FB/mfs/$d/$f"
			cp -Pp "$src" "$FB/mfs/$d/$f"
			n=$((n + 1))
		else
			echo "not in world: $d/$f" >&2; miss=$((miss + 1))
		fi
	done
done
echo "== refreshed rescue + $n files from $W ($miss not in world)"
