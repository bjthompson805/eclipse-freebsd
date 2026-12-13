#!/bin/sh
# WoW's Metal-SOURCE shaders (the ~6% shipped as MSL, and the ones embedded
# in the binary) through the same path as macOS: Apple's own compiler, run
# natively under the Darwin layer (MSL -> AIR), then HakiOS's front end
# (AIR -> NIR). Reports how many compile and how many functions translate.
#
# usage: msl-corpus.sh [OUTDIR]     (default: obj/msl-corpus)
# Needs: darwin.ko loaded, Apple's Metal.xctoolchain in
# /compat/darling/Library/Developer/Toolchains (fetch-metal-toolchain.sh),
# air2nir from graphics/build-mesa.sh host (obj/mesa-host), and the sources
# in ~/Games/wow/msl-corpus/{src,embedded}/*.metal (kept outside git).
set -e
R=$(cd "$(dirname "$0")/../../.." && pwd)
T=/compat/darling/Library/Developer/Toolchains/Metal.xctoolchain/usr/bin
A=${AIR2NIR:-$R/obj/mesa-host/src/compiler/air/air2nir}
C=${MSL_CORPUS:-$HOME/Games/wow/msl-corpus}
O=${1:-$R/obj/msl-corpus}
STD=${MSL_STD:-macos-metal2.3}
mkdir -p "$O/lib"
: > "$O/compile.tsv"
: > "$O/translate.tsv"

for f in "$C"/src/*.metal "$C"/embedded/*.metal; do
	n=$(basename "$f" .metal)
	d=$(basename "$(dirname "$f")")
	lib="$O/lib/$d-$n.metallib"
	if err=$("$T/metal" -std="$STD" -target air64-apple-macos11.0 -c "$f" \
	    -o "$O/lib/$d-$n.air" 2>&1) &&
	    err=$("$T/metallib" "$O/lib/$d-$n.air" -o "$lib" 2>&1); then
		printf '%s/%s\t0\t\n' "$d" "$n" >> "$O/compile.tsv"
	else
		printf '%s/%s\t1\t%s\n' "$d" "$n" \
		    "$(printf '%s' "$err" | grep -m1 'error' | cut -c1-200)" >> "$O/compile.tsv"
		continue
	fi
	for fn in $("$A" --list "$lib" 2>/dev/null | awk '{print $1}'); do
		if err=$(timeout 60 "$A" "$lib" "$fn" 2>&1 >/dev/null); then
			printf '%s/%s:%s\t0\t\n' "$d" "$n" "$fn" >> "$O/translate.tsv"
		else
			printf '%s/%s:%s\t1\t%s\n' "$d" "$n" "$fn" \
			    "$(printf '%s' "$err" | grep -v '^[[:space:]]*$' | head -1 | cut -c1-200)" \
			    >> "$O/translate.tsv"
		fi
	done
done

echo "msl-corpus: $(awk -F'\t' '$2 == 0' "$O/compile.tsv" | wc -l | tr -d ' ') of" \
    "$(wc -l < "$O/compile.tsv" | tr -d ' ') sources compile;" \
    "$(awk -F'\t' '$2 == 0' "$O/translate.tsv" | wc -l | tr -d ' ') of" \
    "$(wc -l < "$O/translate.tsv" | tr -d ' ') functions translate"
echo "compile failures:"
awk -F'\t' '$2 != 0 {print "  " $1 ": " $3}' "$O/compile.tsv" | head -20
echo "translate failures by cause:"
awk -F'\t' '$2 != 0 {print $3}' "$O/translate.tsv" |
    sed -E -e 's/^[^:]*: [^:]*: //' -e 's/%[0-9]+/%N/g' \
        -e 's/\(block [0-9]+, instruction [0-9]+, opcode [0-9]+\)//' |
    sort | uniq -c | sort -rn
