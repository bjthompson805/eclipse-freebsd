#!/usr/bin/env python3
# Print the boot CPU's CTRR C/D bounds and controls (M4+ secondaries-only
# read-only windows) through the m1n1 proxy.
from m1n1.setup import *
regs = {"C_LWR": (3, 0, 11, 0, 0), "C_UPR": (3, 0, 11, 0, 1),
        "D_LWR": (3, 0, 11, 0, 2), "D_UPR": (3, 0, 11, 0, 3),
        "C_CTL": (3, 0, 11, 1, 4), "D_CTL": (3, 0, 11, 1, 5)}
for name, enc in regs.items():
    try:
        print(f"CTRR_{name} = {u.mrs(enc):#x}")
    except Exception as e:
        print(f"CTRR_{name}: {e}")
