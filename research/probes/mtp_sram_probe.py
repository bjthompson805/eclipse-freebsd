#!/usr/bin/env python3
# Bare metal: snapshot MTP SRAM (0x394c00000, 1 MB) before and after starting the MTP ASC,
# report changed ranges + printable strings in them (looking for an early firmware panic/log).
import re, time
from m1n1.setup import *

SRAM, SZ, ASC = 0x394c00000, 0x100000, 0x394600000
before = iface.readmem(SRAM, SZ)
print("SRAM head:", before[:64].hex(), flush=True)
print("nonzero bytes:", sum(1 for b in before if b), flush=True)
p.write32(ASC + 0x44, 0x10)
time.sleep(0.5)
p.write64(ASC + 0x8800, 6 << 52 | 0x220)   # mgmt SetIOPPower INIT
p.write64(ASC + 0x8808, 0)
time.sleep(3)
print(f"cpu_status {p.read32(ASC + 0x48):#x} inbox {p.read32(ASC + 0x8110):#x} outbox {p.read32(ASC + 0x8114):#x}",
      flush=True)
after = iface.readmem(SRAM, SZ)
i = 0
while i < SZ:
    if before[i] != after[i]:
        j = i
        while j < SZ and (after[j] != before[j] or after[j:j + 16] != before[j:j + 16]):
            j += 1
        seg = after[i:j]
        print(f"changed {SRAM + i:#x}..{SRAM + j:#x} ({j - i} bytes)", flush=True)
        for s in re.findall(rb"[\x20-\x7e\n]{6,}", seg)[:40]:
            print("   str:", s.decode(), flush=True)
        if j - i <= 128:
            print("   hex:", seg.hex(), flush=True)
        i = j
    i += 1
