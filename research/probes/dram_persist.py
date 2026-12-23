#!/usr/bin/env python3
# DRAM persistence across a watchdog reset: "write" stores a pattern at ADDR, "read" checks it.
import sys
from m1n1.setup import *
ADDR = 0x10300000000
if sys.argv[1] == "write":
    for i in range(16):
        p.write64(ADDR + 8 * i, 0xc0ffee0000000000 | i)
    p.dc_civac(ADDR, 128)
    print("wrote", [hex(p.read64(ADDR + 8 * i)) for i in range(2)])
else:
    v = [p.read64(ADDR + 8 * i) for i in range(16)]
    ok = sum(v[i] == (0xc0ffee0000000000 | i) for i in range(16))
    print(f"read: {ok}/16 words survived; first {v[0]:#x} {v[1]:#x}")
