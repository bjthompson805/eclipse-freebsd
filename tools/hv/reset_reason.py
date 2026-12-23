#!/usr/bin/env python3
# Read-only: why did the Mac last reset? ADT /chosen boot/reset/panic properties + PMU scratch
# boot_stage (0xf801) / error+panic counts (0xf802) over SPMI (Abbey, sid 0xe, gen4 controller).
from m1n1.setup import *
ch = u.adt["/chosen"]
for k in sorted(ch._properties if hasattr(ch, "_properties") else []):
    pass
for name in dir(ch):
    if any(w in name.lower() for w in ("reset", "panic", "boot-", "wake", "shutdown", "reason", "fault")):
        try:
            print(f"/chosen {name} = {getattr(ch, name)}")
        except Exception as e:
            print(f"/chosen {name}: {e}")
BASE, SID = 0x388714000, 0xe
def readl(addr, n):
    p.write32(BASE + 0x210, (0x38 | (n - 1)) | SID << 8 | addr << 16 | 1 << 15)
    for _ in range(1000):
        if not p.read32(BASE + 0x200) & (1 << 30):
            break
    p.read32(BASE + 0x220)
    d = b""
    while len(d) < n:
        d += p.read32(BASE + 0x220).to_bytes(4, "little")
    return d[:n]
s = readl(0xf800, 16)
print("PMU scratch f800..f80f:", s.hex(" "))
print(f"boot_stage {s[1]:#x}  boot_error_count {s[2] & 15}  panic_count {s[2] >> 4}  f80f {s[15]:#x}")
