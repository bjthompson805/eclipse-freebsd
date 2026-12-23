#!/usr/bin/env python3
# Run m1n1's pcie_init() (T8142 path) and check the N1 endpoint behind the internal root port.
from m1n1.setup import *
ECAM = 0x1cb0000000
print("pcie_init:", p.pcie_init(), flush=True)
print(f"root {p.read32(ECAM):#010x} ltssm {p.read32(ECAM + 0x728) & 0x3f:#x}", flush=True)
p.write32(ECAM + 0x18, 0x00010100)
for f in range(3):
    print(f"01:00.{f}: {p.read32(ECAM + (1 << 20) + (f << 12)):#010x}", flush=True)
