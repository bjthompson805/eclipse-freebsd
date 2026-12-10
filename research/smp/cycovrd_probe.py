#!/usr/bin/env python3
# Read (and try to clear) CYC_OVRD WFI mode on the boot CPU and a started secondary.
from m1n1.setup import *
CYC = (3, 5, 15, 5, 0)
print("features unlocked:", u.cpu_features if hasattr(u, "cpu_features") else "?", flush=True)
print(f"cpu6 CYC_OVRD = {u.mrs(CYC):#x}", flush=True)
p.smp_start_secondaries()
for c in (0, 7):
    v = u.mrs(CYC, call=lambda addr, *a: p.smp_call_sync(c, addr, *a))
    print(f"cpu{c} CYC_OVRD = {v:#x}", flush=True)
    u.msr(CYC, v & ~(3 << 24), call=lambda addr, *a: p.smp_call_sync(c, addr, *a))
    v2 = u.mrs(CYC, call=lambda addr, *a: p.smp_call_sync(c, addr, *a))
    print(f"cpu{c} CYC_OVRD after clear = {v2:#x}", flush=True)
p.reboot()
