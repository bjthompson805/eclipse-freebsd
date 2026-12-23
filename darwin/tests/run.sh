#!/bin/sh
# Loads darwin.ko (if needed) and runs the freestanding Mach-O tests (no
# dyld). Needs a GENERIC-MACH kernel (the svc #0x80 hook).
cd "$(dirname "$0")"
kldstat -q -m darwin || sudo kldload darwin || exit 1
sudo sysctl compat.darwin.nodyld=1 compat.darwin.debug=1 >/dev/null
[ -x darwintest ] || sh build.sh >/dev/null
sync
for t in darwintest darwintest-fat; do
	echo "== $t"
	./$t one "two words"
	echo "exit $?"
done
# back to dyld, or every later dyld-linked test crashes at once
sudo sysctl compat.darwin.nodyld=0 compat.darwin.debug=0 >/dev/null
echo "== dmesg"; dmesg | grep 'darwin:' | tail -8
