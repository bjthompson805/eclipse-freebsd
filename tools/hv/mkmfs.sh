#!/bin/sh
# Build the gzipped UFS mfsroot ($HV/mfs: /rescue + /etc from base.txz, custom /etc/rc) into the FAT tree.
set -e
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
. "$ROOT/tools/env.sh"
cd "$HV"
cp -p "$ROOT"/tools/hv/mfs/etc/* mfs/etc/
mtree -c -k type,mode,link,uid,gid -p mfs | sed -E 's/uid=[0-9]+/uid=0/; s/gid=[0-9]+/gid=0/' > mfs.spec
makefs -t ffs -o version=2 -B little -s "${MFS_SIZE:-100m}" -F mfs.spec mfsroot.img mfs > /dev/null
gzip -9 -c mfsroot.img > fat/boot/mfsroot.gz
ls -la fat/boot/mfsroot.gz
