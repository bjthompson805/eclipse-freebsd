#!/bin/sh
# Boot with only the selected lines of n1bt-init.txt replayed (plus the pre-scan block); print the scan outcome.
# Usage: n1bt-bisect.sh <sed line selection, e.g. "6,8p;41,85p"> <tag>
set -e
cd $HOME/m1n1-env
sed -n "$1" freebsd/mfs/etc/n1bt-init.txt > freebsd/mfs/etc/n1bt-sub.txt
sh freebsd/mkmfs.sh > logs/mkmfs.txt 2>&1
HV_CPUS=6 TAIL=240 freebsd/run.sh /tmp/k-lescan > logs/n1-bt-lescan-run.txt 2>&1 || true
cp logs/freebsd-last-vuart.txt logs/n1-bt-bisect-$2.txt
echo "== $1: $(grep -c 'BD_ADDR [0-9a-f][0-9a-f]:' logs/n1-bt-bisect-$2.txt) reports, $(grep -c 'bt vendor ff3e' logs/n1-bt-bisect-$2.txt) ff3e errors, $(grep -c 'bytes from' logs/n1-bt-bisect-$2.txt) pings"
