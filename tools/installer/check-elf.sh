#!/bin/sh
# check-elf.sh ROOT: every ELF program and shared library in ROOT finds the
# shared libraries it needs, as rtld would in ROOT: in its RUNPATH/RPATH
# ($ORIGIN expanded), the directories of ROOT's ldconfig settings, or the
# standard ones. Lists what is missing and fails if anything is; quiet
# otherwise. desktop.sh runs it after trimming the live root.
set -eu
r=${1:?usage: check-elf.sh ROOT}
r=$(cd "$r" && pwd)

# The library directories rtld searches: the standard ones, and those
# ldconfig is given (rc.d/ldconfig: /usr/local/libdata/ldconfig/*).
dirs="/lib /usr/lib /usr/local/lib"
for f in "$r"/usr/local/libdata/ldconfig/* "$r"/etc/ld-elf.so.conf; do
	[ -f "$f" ] && dirs="$dirs $(grep -v '^#' "$f" | tr '\n' ' ')"
done

find "$r" -path "$r/usr/lib/debug" -prune -o -path "$r/dev" -prune -o \
    -type f \( -perm -u+x -o -name '*.so' -o -name '*.so.*' \) -print |
while read -r f; do
	out=$(readelf -d "$f" 2>/dev/null) || continue
	[ -n "$out" ] || continue
	origin=${f%/*}
	origin=/${origin#"$r"/}
	rpath=$(printf '%s\n' "$out" | sed -n 's/.*(R\(UN\)\{0,1\}PATH).*\[\(.*\)\]/\2/p' |
	    tr ':' ' ' | sed "s|\$ORIGIN|$origin|g; s|\${ORIGIN}|$origin|g")
	printf '%s\n' "$out" | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p' | while read -r lib; do
		found=
		for d in $rpath $dirs; do
			[ -e "$r$d/$lib" ] && { found=1; break; }
		done
		[ -n "$found" ] || echo "${f#"$r"}: needs $lib"
	done
done > "$r.missing" || :
if [ -s "$r.missing" ]; then
	echo "check-elf.sh: libraries missing in $r:" >&2
	sort "$r.missing" | head -40 >&2
	n=$(wc -l < "$r.missing" | tr -d ' ')
	rm -f "$r.missing"
	echo "($n in all)" >&2
	exit 1
fi
rm -f "$r.missing"
