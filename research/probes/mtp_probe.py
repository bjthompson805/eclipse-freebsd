#!/usr/bin/env python3
# MTP (keyboard/trackpad coprocessor) state as iBoot leaves it, read-only:
# ASC CPU control, mailbox v4 regs, MTP DART config, DockChannel HID FIFO levels.
import time
from m1n1.setup import *

def rd(a):
    try:
        return f"{p.read32(a):08x}"
    except Exception as e:
        return f"ERR({e})"

ASC, MBOX, DART, DC = 0x394600000, 0x394608000, 0x394800000, 0x394b28000
print(f"ASC cpu_control {rd(ASC + 0x44)}", flush=True)
print("MBOX " + " ".join(f"{o:x}:{rd(MBOX + o)}" for o in range(0, 0x40, 4)), flush=True)
print("MBOX+0x8000.. " + " ".join(f"{o:x}:{rd(MBOX + o)}" for o in range(0x8000, 0x8040, 4)), flush=True)
print(f"DART params {rd(DART)} {rd(DART + 4)} {rd(DART + 8)} {rd(DART + 0xc)} "
      f"protect {rd(DART + 0x200)} {rd(DART + 0x204)} {rd(DART + 0x208)} diaglock {rd(DART + 0x210)}", flush=True)
print("DART tcr  " + " ".join(rd(DART + 0x1000 + 4 * s) for s in range(16)), flush=True)
print("DART ttbr " + " ".join(rd(DART + 0x1400 + 4 * s) for s in range(4)), flush=True)
print(f"DART enable {rd(DART + 0xc00)} error {rd(DART + 0x100)}", flush=True)
print("DC irq " + " ".join(rd(0x394b14000 + o) for o in range(0, 0x40, 4)), flush=True)
for name, off in (("rmt-config", 0), ("rmt-data", 0x4000), ("config", 0x8000), ("data", 0xc000)):
    print(f"DC {name}: " + " ".join(f"{o:x}:{rd(DC + off + o)}" for o in range(0, 0x40, 4)), flush=True)
for i in range(20):
    print(f"t={i}s data rx_count {rd(DC + 0xc02c)} tx_free {rd(DC + 0xc014)} "
          f"rmt rx_count {rd(DC + 0x402c)} tx_free {rd(DC + 0x4014)}", flush=True)
    time.sleep(1)
