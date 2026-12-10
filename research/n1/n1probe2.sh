#!/bin/sh
# n1probe2.sh RUN "image holes" "memswap holes" : like n1probe.sh with secondary-buffer holes too
set -e
F=~/code/freebsd-src-m5/sys/arm64/apple/apple_n1.c
cp $F /tmp/n1-probe-orig.c
[ -n "$2" ] && sed -i '' "s|	/\* HOLES \*/|	$2,|" $F
[ -n "$3" ] && sed -i '' "s|	/\* SECHOLES \*/|	$3,|" $F
~/m1n1-env/freebsd/kbuild.sh || { cp /tmp/n1-probe-orig.c $F; exit 1; }
cp /tmp/n1-probe-orig.c $F
cp ~/m1n1-env/obj$HOME/code/freebsd-src-m5/arm64.aarch64/sys/GENERIC/kernel /tmp/n1-kernel$1
HV_CPUS=6 TAIL=165 ~/m1n1-env/freebsd/run.sh /tmp/n1-kernel$1 > ~/m1n1-env/logs/n1-run$1.txt 2>&1 || true
grep -a -E 'apple_n10: (exec|secondary probe|DART SID|DART map|secondary memory)|cycle took|panic' ~/m1n1-env/logs/n1-run$1.txt | tail -8
