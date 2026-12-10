#!/bin/sh
# n1bisect.sh RUN LO HI MAPNAMES : find the last 16K page in [LO,HI) the firmware reads (hole faults)
run=$1; lo=$(($2)); hi=$(($3)); names=$4
while [ $((hi - lo)) -gt $((0x4000)) ]; do
	mid=$(( ((lo + hi) / 2) & ~0x3fff ))
	[ $mid -le $lo ] && mid=$((lo + 0x4000))
	h=$(printf '%#x-%#x' $mid $((mid + 0x4000)))
	out=$(~/m1n1-env/freebsd/n1probe.sh $run "$(python3 ~/m1n1-env/freebsd/n1holes.py $names $h)")
	f=$(echo "$out" | grep -o 'DART SID 1 status [^ ]* address [0-9a-f:]*')
	echo "run $run hole $h: ${f:-no fault}" >> ~/m1n1-env/logs/n1-bisect.txt
	if [ -n "$f" ]; then lo=$mid; else hi=$mid; fi
	run=$((run + 1))
done
printf 'last read page %#x (first unread %#x)\n' $lo $hi >> ~/m1n1-env/logs/n1-bisect.txt
