#!/usr/bin/env python3
# Non-blocking look at the secondaries' spin table: start them, dump entries, then post a call by
# hand (write args/target, sev) and watch whether flag/target/retval move. Never blocks the proxy.
# Usage: smp_spin_probe.py <spin_table off> <smp_id off> <wfe_mode off>   (hex, from m1n1.elf)
import sys, time, struct
from m1n1.setup import *
st, fn, wm = (int(a, 16) for a in sys.argv[1:4])
B = p.get_base(); print(f"u.base={u.base:#x} get_base={B:#x}", flush=True)
ST = B + st
def ent(i):
    return struct.unpack("<8Q", iface.readmem(ST + 64 * i, 64))
p.smp_start_secondaries()
print("wfe_mode =", p.read8(B + wm), flush=True)
for i in (0, 7):
    print(f"cpu{i} before: mpidr={ent(i)[0]:#x} flag={ent(i)[1]} target={ent(i)[2]:#x}", flush=True)
for i in (0, 7):
    e = ent(i)
    p.write64(ST + 64 * i + 2 * 8, B + fn)   # target
    u.exec(0xd503209f)  # sev
    time.sleep(0.5)
    e2 = ent(i)
    print(f"cpu{i} after post+sev: flag {e[1]}->{e2[1]} target={e2[2]:#x} retval={e2[7]:#x}", flush=True)
    p.write64(ST + 64 * i + 2 * 8, 0)
p.reboot()
