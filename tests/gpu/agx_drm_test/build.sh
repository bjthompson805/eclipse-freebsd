#!/bin/sh
# Static aarch64 agxtest against the kernel build's sysroot; installs it into the MFS.
set -e
ROOT=$(cd "$(dirname "$0")/../../.." && pwd)
. "$ROOT/tools/env.sh"
S=$OBJ$SRC/arm64.aarch64/tmp
D=$(dirname "$0")
cc -target aarch64-unknown-freebsd15.1 --sysroot=$S -static -O2 -Wall \
	-I$MESA/include/drm-uapi \
	-I$SRC/sys/arm64/apple \
	-o "$OBJ/agxtest" "$D/agxtest.c"
mkdir -p "$HV/mfs/root"
install -m 755 "$OBJ/agxtest" "$HV/mfs/root/agxtest"
echo "== agxtest built"
