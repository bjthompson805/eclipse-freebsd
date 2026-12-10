#!/bin/sh
# 10 CPUs + NVMe, idle spin on one cluster only (m5_idle_spin mask 1=E 2=P), N runs each.
cd ~/m1n1-env
for v in ${VARIANTS:-1 2}; do
  IMG=$PWD/obj/smp/${TAG:-spin}$v.bin
  NATIVE_IMAGE=$IMG M1N1_BIN=${M1N1:-$PWD/obj/smp/m1n1-prime-ctrrnm.bin} BOOT_DISK_SIZE=96m \
   NATIVE_MFSROOT=$PWD/obj/smp/report-mfsroot.gz NATIVE_LOADER="kern.smp.disabled=\"0\"
hw.apple_aic.xnu_pm=\"${XNU_PM:-2}\"
machdep.m5_idle_spin=\"$v\"${EXTRA_LOADER:+
$EXTRA_LOADER}" sh freebsd/native.sh > logs/${TAG:-spin}$v-build.log 2>&1 || exit 1
  for r in $(seq 1 ${RUNS:-3}); do
    rm -f logs/${TAG:-spin}$v-$r-report.txt
    (timeout 900 nc -l 9999 > logs/${TAG:-spin}$v-$r-report.txt &)
    echo "== spin=$v run $r"; sh freebsd/proxy-try.sh $IMG 2>&1 | tail -3
    sleep 5; pkill -f 'nc -l 9999'
    echo "report bytes: $(wc -c < logs/${TAG:-spin}$v-$r-report.txt)"
    # RATE=1 runs all three (estimating a success rate); UNTIL_OK=1 stops at
    # the first report (a measurement only a good boot prints); otherwise the
    # first failure answers the question.
    if [ -n "${UNTIL_OK:-}" ]; then
      [ -s logs/${TAG:-spin}$v-$r-report.txt ] && break
    elif [ -z "${RATE:-}" ]; then
      [ -s logs/${TAG:-spin}$v-$r-report.txt ] || break
    fi
  done
done
