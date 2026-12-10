#!/bin/sh
# Runs air2nir (HakiOS's AIR -> NIR front end in mesa-aurora, branch
# m5-metal) over every module of WoW's AIR corpus and reports how many
# translate (nir_validate passing) and why the others don't.
#
# usage: air-corpus.sh [OUTDIR]     (default: ~/m1n1-env/obj/air-corpus)
# Needs: the native build ~/m1n1-env/obj/mesa-m5-native (ninja
# src/compiler/air/air2nir) and the corpus ~/Games/wow/air-corpus (*.bc,
# extracted from the game's mtl_1_1 .bls files; kept outside git).
set -e
A=${AIR2NIR:-$HOME/m1n1-env/obj/mesa-m5-native/src/compiler/air/air2nir}
C=${AIR_CORPUS:-$HOME/Games/wow/air-corpus}
O=${1:-$HOME/m1n1-env/obj/air-corpus}
mkdir -p "$O"

if [ "${AIR_CORPUS_ONE:-}" ]; then
	# one module: name, exit status, first line of the error
	f=$AIR_CORPUS_ONE
	err=$(timeout 60 "$A" "$f" 2>&1 >/dev/null) && rc=0 || rc=$?
	printf '%s\t%s\t%s\n' "$(basename "$f" .bc)" "$rc" \
	    "$(printf '%s' "$err" | grep -v '^[[:space:]]*$' | head -1 | cut -c1-200)"
	exit 0
fi

ls "$C"/*.bc | xargs -P "$(sysctl -n hw.ncpu)" -I{} \
    env AIR_CORPUS_ONE={} sh "$0" "$O" > "$O/results.tsv"
total=$(wc -l < "$O/results.tsv")
pass=$(awk -F'\t' '$2 == 0' "$O/results.tsv" | wc -l)
echo "air-corpus: $((pass)) of $((total)) translate"
# failures by cause (numbers and names folded)
awk -F'\t' '$2 != 0 {print $3}' "$O/results.tsv" |
    sed -E -e 's/^[^:]*: [^:]*\.bc: //; s/%[0-9]+/%N/g' \
        -e 's/\(block [0-9]+, instruction [0-9]+, opcode [0-9]+\)//' \
        -e 's/attribute [0-9]+ \(in_[A-Za-z0-9_]*\)/attribute N (in_X)/' |
    sort | uniq -c | sort -rn
