#!/bin/sh
# Offline load check for the MFS module chain: each module's undefined symbols must be defined by the
# kernel or a module loaded before it (rc's order). Run before every boot that changes a module.
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
. "$ROOT/tools/env.sh"
K=$KERNEL_FILE
M=$HV/mfs/boot/modules
H=$(mktemp); trap 'rm -f $H' EXIT
nm -g --defined-only $K | awk '{print $3}' | sort -u > $H
bad=0
for m in linuxkpi_video dmabuf lindebugfs drm ttm appledrm; do
	miss=$(nm -u $M/$m.ko | awk '{print $2}' | sort -u | comm -23 - $H | grep -v '^__this_linker_file$')
	if [ -n "$miss" ]; then echo "$m.ko: missing $(echo $miss | wc -w): $(echo $miss | cut -c1-300)"; bad=1; fi
	nm -g --defined-only $M/$m.ko | awk '{print $3}' >> $H; sort -u -o $H $H
done
[ $bad = 0 ] && echo "== module chain links"
exit $bad
