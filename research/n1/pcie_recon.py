#!/usr/bin/env python3
# Read-only: state of the T8142 apcie shared windows as iBoot leaves them (ADT reg idx in comments).
from m1n1.setup import *
import sys
if "--power" in sys.argv:
    print("pmgr_adt_power_enable:", p.pmgr_adt_power_enable("/arm-io/apcie"), flush=True)
# Ordered safest first: a faulting read wedges the proxy for everything after it.
W = [("port0 cfg", 0x488028000, 0x20), ("port0 +0x800", 0x488028800, 0x40), ("lane0[2]+0x10000", 0x48F010000, 0x20),
     ("lane1", 0x48F014000, 0x10), ("phy[3]", 0x48F020000, 0x20),
     ("phycmn[2]+0x4000", 0x48F004000, 0x20), ("phy[2]+0x8000", 0x48F008000, 0x20), ("phyip[4]", 0x48F040000, 0x10),
     ("reg6", 0x48D044000, 0x20), ("reg7", 0x48D980800, 0x20),
     ("port0 intr", 0x488024000, 0x20), ("port0 r4", 0x488048000, 0x10), ("port0 r5", 0x488044000, 0x10),
     ("port0 r1", 0x48803C000, 0x20), ("phybase[2]+0", 0x48F000000, 0x10)]
for name, base, n in W:
    vals = []
    for off in range(0, n, 4):
        try:
            vals.append(f"{p.read32(base + off):08x}")
        except Exception as e:
            print(f"{name}: fault at {base + off:#x}, stopping", flush=True)
            raise SystemExit(1)
    print(f"{name:18s} {base:#x}: " + " ".join(vals), flush=True)
