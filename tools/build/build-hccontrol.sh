#!/bin/sh
# Cross-build hccontrol from freebsd/src (le.c getopt fix: char ch -> int ch, which hangs
# on arm64 where char is unsigned) against a base.txz sysroot and install it into the MFS.
# Rerun after mfs-extras.sh (which would otherwise keep the base.txz binary). Then mkmfs.sh.
set -e
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
. "$ROOT/tools/env.sh"
FB=$HV
S=$(mktemp -d)
trap 'rm -rf "$S"' EXIT
tar xf $FB/dl/base.txz -C "$S" ./usr/include ./usr/lib ./lib
cd "$SRC/usr.sbin/bluetooth/hccontrol"
clang --target=aarch64-unknown-freebsd15.0 --sysroot="$S" -fuse-ld=lld -O2 -w -o "$S/hccontrol" \
	send_recv.c link_policy.c link_control.c le.c host_controller_baseband.c info.c status.c \
	node.c hccontrol.c util.c adv_data.c -lbluetooth
rm -f $FB/mfs/usr/sbin/hccontrol
install -m 555 "$S/hccontrol" $FB/mfs/usr/sbin/hccontrol
echo "== hccontrol installed into the MFS"
