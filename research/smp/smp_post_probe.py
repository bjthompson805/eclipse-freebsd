#!/usr/bin/env python3
# Post calls by hand into a secondary's spin table (never blocks the proxy) and watch the result.
# Usage: smp_post_probe.py <spin_table off> <cpu> <func off>[,<func off>...]   (hex, image-relative)
import sys, time, struct
from m1n1.setup import *
st, cpu, fns = int(sys.argv[1], 16), int(sys.argv[2]), [int(f, 16) for f in sys.argv[3].split(",")]
B = p.get_base(); E = B + st + 64 * cpu
ent = lambda: struct.unpack("<8Q", iface.readmem(E, 64))
p.smp_start_secondaries()
for fn in fns:
    e = ent()
    p.write64(E + 16, B + fn); u.exec(0xd503209f)  # target, sev
    for _ in range(20):
        time.sleep(0.1)
        if ent()[2] == 0: break
    e2 = ent()
    print(f"cpu{cpu} fn+{fn:#x}: flag {e[1]}->{e2[1]} target={e2[2]:#x} retval={e2[7]:#x}", flush=True)
    if e2[2] != 0:
        print("  (call did not complete)", flush=True); break
p.reboot()
