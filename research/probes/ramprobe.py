#!/usr/bin/env python3
# Write or read a marker block in RAM, to check what survives a watchdog reset.
# Usage: ramprobe.py write|read [addr]
import sys
from m1n1.setup import *

addr = int(sys.argv[2], 0) if len(sys.argv) > 2 else 0x10300000000
pattern = [0x4d354253 ^ i for i in range(64)]  # "M5BS" ^ i

if sys.argv[1] == "write":
    for i, v in enumerate(pattern):
        p.write32(addr + 4 * i, v)
    p.dc_civac(addr, 256)
    print(f"wrote marker @ {addr:#x}")
else:
    got = [p.read32(addr + 4 * i) for i in range(64)]
    ok = sum(a == b for a, b in zip(got, pattern))
    print(f"read @ {addr:#x}: {ok}/64 words intact; first: {got[0]:#010x}")
