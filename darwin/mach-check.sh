#!/bin/sh
# After booting kernel.m5-mach: is Mach IPC alive? Runs NextBSD's in-kernel tests
# (reading the test sysctls runs them) and machmsg (a userland mach_msg round trip).
# Usage: sh mach-check.sh   (builds machmsg next to itself on first use)
cd "$(dirname "$0")"
echo "== kernel: $(sysctl -n kern.bootfile) $(sysctl -n kern.ident)"
echo "== dmesg (mach)"; dmesg | grep -iE 'mach' | grep -viE 'machdep|machine' | tail -20
echo "== sysctl mach"; sysctl mach 2>&1 | grep -v '^mach.test' | head -40
echo "== mach.test_port_lifecycle (expect 100): $(sysctl -n mach.test_port_lifecycle)"
echo "== mach.test_in_kernel_mqueue: $(sysctl -n mach.test_in_kernel_mqueue)"
echo "== stats: ports $(sysctl -n mach.stats.ports_in_use) kmsgs $(sysctl -n mach.stats.kmsgs_in_use)"
[ -x machmsg ] || cc -O2 -o machmsg machmsg.c || exit 1
echo "== machmsg"; ./machmsg
