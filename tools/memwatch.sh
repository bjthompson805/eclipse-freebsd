#!/bin/sh
# What uses the Mac's memory while macOS runs, to find what makes the Apple
# jail's guard stop it (system/rc.d/darwin, apple_guard). It only reads.
#
# Usage: sudo sh tools/memwatch.sh OUT [SECONDS]
#
# OUT/log gets a line every 2 s: the free memory as the guard counts it,
# where the rest is (MB), the Apple jail's processes and the largest ones.
# OUT/objects-N, OUT/kmem-N and OUT/ps-N are full lists, taken each time
# the free memory has fallen by another 1024 MB.
set -u
OUT=${1:?usage: memwatch.sh OUT [SECONDS]}
END=$(($(date +%s) + ${2:-1800}))
mkdir -p "$OUT"
PG=$(sysctl -n hw.pagesize)
s() { sysctl -n "vm.stats.vm.v_$1_count"; }
mb() { echo $(($1 * PG / 1048576)); }
last=999999
n=0
while [ "$(date +%s)" -lt "$END" ]; do
	arc=$(sysctl -n kstat.zfs.misc.arcstats.size)
	min=$(sysctl -n kstat.zfs.misc.arcstats.c_min)
	f=$(s free) i=$(s inactive)
	free=$((((f + i) * PG + arc - min) / 1048576))
	{
		printf '%s free %5d | free %d inact %d active %d laundry %d wired %d (arc %d) | ' \
		    "$(date +%T)" "$free" "$(mb "$f")" "$(mb "$i")" \
		    "$(mb "$(s active)")" "$(mb "$(s laundry)")" \
		    "$(mb "$(s wire)")" $((arc / 1048576))
		ps -ax -o jid= -o rss= -o pid= -o comm= | sort -k2 -rn | awk '
		    $1 != 0 { jn++; js += $2 }
		    NR <= 7 { t = t sprintf(" %s[%s]=%d", $4, $3, $2 / 1024) }
		    END { printf "jail %d procs, rss %d |%s\n", jn, js / 1024, t }'
	} >> "$OUT/log"
	if [ "$free" -lt $((last - 1024)) ]; then
		n=$((n + 1))
		last=$free
		vmstat -o > "$OUT/objects-$n"
		{ vmstat -m; vmstat -z; } > "$OUT/kmem-$n"
		ps -axww -o jid,pid,rss,vsz,etime,command > "$OUT/ps-$n"
		echo "$(date +%T) lists $n taken at $free MB free" >> "$OUT/log"
	fi
	sleep 2
done
