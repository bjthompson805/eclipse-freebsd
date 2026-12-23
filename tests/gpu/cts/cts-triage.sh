#!/rescue/sh
# Triage a cts-run.sh list on /cts: failing cases, crashed chunks, single
# reruns with their output, and the rest of each crashed chunk.
# Usage: cts-triage.sh <caselist name>
list=${1:?case list}
cts=/cts
out=$cts/results/$list
tri=$out/triage
mkdir -p "$tri"
PATH=$cts/bin:/usr/bin:/usr/sbin:/rescue
export PATH
export LD_LIBRARY_PATH=$cts/lib:/root/vkstore-libs
export VK_DRIVER_FILES=/root/vkstore-libs/hk.json

run() {	# run <name> <caselist file>
	(cd "$cts" && timeout 300 ./deqp-vk --deqp-caselist-file="$2" \
	    --deqp-log-filename="$tri/$1.qpa" --deqp-log-images=disable \
	    --deqp-log-shader-sources=disable --deqp-archive-dir="$cts/data" \
	    > "$tri/$1.out" 2>&1)
	echo "TRIAGE $1: exit $?"
}

: > "$tri/failing.txt"
for q in "$out"/c*.qpa; do
	awk '/^#beginTestCaseResult/ { c = $2 }
	    /StatusCode="(Fail|QualityWarning|InternalError|Crash|Timeout)"/ { print c }' \
	    "$q" >> "$tri/failing.txt"
done
echo "TRIAGE failing: $(wc -l < "$tri/failing.txt")"
n=0
for c in $(head -${TRIAGE_FAILS:-1000} "$tri/failing.txt"); do
	n=$((n + 1))
	echo "TRIAGE fail $n: $c"
	echo "$c" > "$tri/f$n.txt"
	run "f$n" "$tri/f$n.txt"
	grep -a -B2 -A12 "^Test case '$c'" "$tri/f$n.out" | grep -av '^$' | head -30
	echo "TRIAGE f$n log:"
	grep -a "<Text>\|<Number \|<Message\|Result StatusCode" "$tri/f$n.qpa" | sed 's/^[[:space:]]*//' | head -40
done
for o in "$out"/c*.out; do
	# An aborted run still prints its totals.
	grep -q "Test run totals" "$o" && ! grep -q "Test run was ABORTED" "$o" &&
	    continue
	chunk=${o##*/}; chunk=${chunk%.out}
	last=$(grep -a '^#beginTestCaseResult' "$out/$chunk.qpa" | tail -1 | cut -d' ' -f2)
	echo "TRIAGE crash in $chunk at $last; output tail:"
	tail -15 "$o"
	echo "$last" > "$tri/$chunk-last.txt"
	run "$chunk-last" "$tri/$chunk-last.txt"
	tail -25 "$tri/$chunk-last.out"
	[ -n "$TRIAGE_NO_REST" ] && continue
	awk -v l="$last" 'seen { print } $0 == l { seen = 1 }' "$out/chunks/$chunk" > "$tri/$chunk-rest.txt"
	echo "TRIAGE $chunk: $(wc -l < "$tri/$chunk-rest.txt") cases after the crash"
	run "$chunk-rest" "$tri/$chunk-rest.txt"
	grep -a -A6 'Test run totals' "$tri/$chunk-rest.out" | tr -s ' \n' ' '; echo
	awk '/^#beginTestCaseResult/ { c = $2 }
	    /StatusCode="(Fail|QualityWarning|InternalError|Crash|Timeout)"/ { print "TRIAGE rest fail: " c }' \
	    "$tri/$chunk-rest.qpa"
	{ grep -q "Test run totals" "$tri/$chunk-rest.out" && ! grep -q "Test run was ABORTED" "$tri/$chunk-rest.out"; } ||
	    echo "TRIAGE $chunk-rest crashed at $(grep -a '^#beginTestCaseResult' "$tri/$chunk-rest.qpa" | tail -1 | cut -d' ' -f2)"
done
sync
