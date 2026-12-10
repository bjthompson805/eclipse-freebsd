#!/rescue/sh
# Run a deqp-vk case list in resumable chunks under /cts (zroot/cts).
# Usage: cts-run.sh <caselist name> <seconds budget>
# Each chunk of CHUNK cases leaves results/<list>/<n>.qpa, .out and a .done
# marker; a later boot skips done chunks. Stops when the budget is spent or
# the GPU stops retiring renders.
list=${1:?case list}
budget=${2:-480}
CHUNK=${CHUNK:-500}
cts=/cts
out=$cts/results/$list
mkdir -p "$out/chunks"
PATH=$cts/bin:/usr/bin:/usr/sbin:/rescue
export PATH
export LD_LIBRARY_PATH=$cts/lib:/root/vkstore-libs
export VK_DRIVER_FILES=/root/vkstore-libs/hk.json
if [ ! -f "$out/chunks/.split" ]; then
	split -l "$CHUNK" -a 4 "$cts/mustpass/$list.txt" "$out/chunks/c"
	touch "$out/chunks/.split"
fi
start=$(date +%s)
for c in "$out"/chunks/c*; do
	n=${c##*/}
	[ -f "$out/$n.done" ] && continue
	if [ $(( $(date +%s) - start )) -ge "$budget" ]; then
		echo "CTS $list: budget spent"
		break
	fi
	retired=$(sysctl -n dev.apple_agx.0.renders_retired)
	published=$(sysctl -n dev.apple_agx.0.renders)
	(cd "$cts" && timeout 600 ./deqp-vk --deqp-caselist-file="$c" \
	    --deqp-log-filename="$out/$n.qpa" --deqp-log-images=disable \
	    --deqp-log-shader-sources=disable --deqp-archive-dir="$cts/data" \
	    > "$out/$n.out" 2>&1)
	status=$?
	last=$(grep -a '^#beginTestCaseResult' "$out/$n.qpa" 2>/dev/null | tail -1 | cut -d' ' -f2)
	totals=$(grep -a -A6 'Test run totals' "$out/$n.out" | tr -s ' \n' ' ')
	echo "CTS $list $n: exit $status, $totals"
	[ "$status" -eq 0 ] || echo "CTS $list $n: last case $last"
	touch "$out/$n.done"
	sync
	now_r=$(sysctl -n dev.apple_agx.0.renders_retired)
	now_p=$(sysctl -n dev.apple_agx.0.renders)
	if [ $((now_p - now_r)) -gt 0 ] && [ $((published - retired)) -eq 0 ]; then
		echo "CTS $list: renders not retiring ($now_r/$now_p), stopping"
		break
	fi
done
done=$(ls "$out"/*.done 2>/dev/null | wc -l)
total=$(ls "$out"/chunks/c* | wc -l)
echo "CTS $list: $done/$total chunks done"
