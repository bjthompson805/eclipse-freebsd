#!/usr/bin/env python3
# USB0 DART (0x402f00000, T8110 v2.4) on bare metal: can TCR/ENABLE/TTBR be written?
# Writes only the DART config of USB0's idle controller (the proxy uses USB1), then restores it.
from m1n1.setup import *

for base in (0x402f00000, 0x402f80000):
    r = lambda o: p.read32(base + o)
    print(f"== DART {base:#x}: params {r(0):#x} {r(4):#x} {r(8):#x} {r(0xc):#x} "
          f"protect {r(0x200):#x} {r(0x204):#x} {r(0x208):#x} diaglock {r(0x210):#x}", flush=True)
    print("  tcr  " + " ".join(f"{r(0x1000 + 4 * s):x}" for s in range(17)), flush=True)
    print("  ttbr " + " ".join(f"{r(0x1400 + 4 * s):x}" for s in range(4)), flush=True)
    print(f"  enable {r(0xc00):#x} error {r(0x100):#x}", flush=True)
    for sid in (0, 1):
        old = r(0x1000 + 4 * sid)
        p.write32(base + 0x1000 + 4 * sid, 0x6)
        bp = r(0x1000 + 4 * sid)
        p.write32(base + 0x1000 + 4 * sid, 0x1)
        tr = r(0x1000 + 4 * sid)
        p.write32(base + 0x1000 + 4 * sid, old)
        print(f"  sid {sid}: write 6 -> {bp:#x}, write 1 -> {tr:#x}, restored {r(0x1000 + 4 * sid):#x}",
              flush=True)
    oldt = r(0x1400)
    p.write32(base + 0x1400, 0x12345 << 2 | 1)
    print(f"  ttbr0 write -> {r(0x1400):#x}", flush=True)
    p.write32(base + 0x1400, oldt)
