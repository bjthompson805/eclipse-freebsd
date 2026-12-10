#!/usr/bin/env python3
# Read-only: is the internal PCIe (apcie, N1 Wi-Fi) up as iBoot left it? Dump ECAM IDs and port/PHY state.
from m1n1.setup import *
ECAM = 0x1cb0000000
def cfg(bus, dev, fn, off):
    return p.read32(ECAM + (bus << 20) + (dev << 15) + (fn << 12) + off)
for b, d, f in ((0, 0, 0), (0, 1, 0), (1, 0, 0), (1, 0, 1), (1, 0, 2)):
    try:
        print(f"{b:02x}:{d:02x}.{f}: id {cfg(b, d, f, 0):#010x} cmd/sts {cfg(b, d, f, 4):#010x} "
              f"class {cfg(b, d, f, 8):#010x} buses {cfg(b, d, f, 0x18):#010x}", flush=True)
    except Exception as e:
        print(f"{b:02x}:{d:02x}.{f}: {e}", flush=True)
for name, a in (("port0 +0x80", 0x488028080), ("port0 +0x800", 0x488028800), ("port0 +0x804", 0x488028804),
                ("phy0", 0x48f010000), ("perst pad", 0x39a000300)):
    try:
        print(f"{name}: {p.read32(a):#010x}", flush=True)
    except Exception as e:
        print(f"{name}: {e}", flush=True)
try:
    print(f"root LTSSM (cfg 0x728): {cfg(0, 0, 0, 0x728):#010x}", flush=True)
except Exception as e:
    print(e)
