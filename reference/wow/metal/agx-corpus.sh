#!/bin/sh
# WoW's shaders all the way to M5 machine code, offline: air_agx (mesa-aurora
# m5-metal, src/asahi/metal) over the AIR corpus (~/Games/wow/air-corpus/*.bc)
# and the Metal-source corpus compiled by msl-corpus.sh
# (obj/msl-corpus/lib/*.metallib). Reports, per stage, how many
# compile, fail or are skipped, and the failures by cause.
#
# usage: agx-corpus.sh [OUTDIR]     (default: obj/agx-corpus)
#        AIR_AGX_SAMPLES=1|2|4|8 sets the fragments' sample count (default 1)
# Needs air_agx from graphics/build-mesa.sh host (obj/mesa-host).
set -e
R=$(cd "$(dirname "$0")/../../.." && pwd)
X=${AIR_AGX:-$R/obj/mesa-host/src/asahi/metal/air_agx}
C=${AIR_CORPUS:-$HOME/Games/wow/air-corpus}
L=${MSL_LIBS:-$R/obj/msl-corpus/lib}
O=${1:-$R/obj/agx-corpus}
mkdir -p "$O"

if [ "${AGX_CORPUS_ONE:-}" ]; then
	f=$AGX_CORPUS_ONE
	out=$(timeout 120 "$X" "$f" 2>/dev/null) && rc=0 || rc=$?
	if [ -n "$out" ]; then
		printf '%s\n' "$out" | sed "s|^|$(basename "$f")\t|"
	else
		printf '%s\t?\t?\tfail\tcrash (exit %s)\n' "$(basename "$f")" "$rc"
	fi
	exit 0
fi

{ ls "$C"/*.bc; ls "$L"/*.metallib 2>/dev/null || true; } |
    xargs -P "$(sysctl -n hw.ncpu)" -I{} env AGX_CORPUS_ONE={} sh "$0" "$O" \
    > "$O/results.tsv"
echo "agx-corpus: file, function, stage, result"
awk -F'\t' '{print $3 " " $4}' "$O/results.tsv" | sort | uniq -c
echo "failures by cause:"
awk -F'\t' '$4 == "fail" {print $3 ": " $5}' "$O/results.tsv" |
    sed -E -e 's/[0-9]+/N/g' | sort | uniq -c | sort -rn | head -30
