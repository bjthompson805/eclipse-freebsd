#!/bin/sh
# n1bisect2.sh RUN LO HI : last 16K page of the secondary (memswap) buffer the firmware touches
run=$1; lo=$(($2)); hi=$(($3))
while [ $((hi - lo)) -gt $((0x4000)) ]; do
	mid=$(( ((lo + hi) / 2) & ~0x3fff ))
	[ $mid -le $lo ] && mid=$((lo + 0x4000))
	h=$(printf '{ %#x, %#x }' $mid $((mid + 0x4000)))
	out=$(~/m1n1-env/freebsd/n1probe2.sh $run "" "$h")
	f=$(echo "$out" | grep -o 'DART SID 1 status [^ ]* address [0-9a-f:]*')
	echo "run $run memswap hole $h: ${f:-no fault}" >> ~/m1n1-env/logs/n1-bisect.txt
	if [ -n "$f" ]; then lo=$mid; else hi=$mid; fi
	run=$((run + 1))
done
printf 'memswap: last touched page %#x (first untouched %#x)\n' $lo $hi >> ~/m1n1-env/logs/n1-bisect.txt
