#!/usr/bin/env python3
# Read-only: PMU (Abbey, SPMI USID 0xe on the gen4 controller at 0x388714000) RTC counter and offset.
# time = (counter[48b @0x2002, 65536 Hz] + 2 * offset[signed 48b @0x2100, 1/32768 s]) >> 16
import time
from m1n1.setup import *

BASE, SID = 0x388714000, 0xe
STATUS, CMD, REPLY, RX_EMPTY = 0x200, 0x210, 0x220, 1 << 30
EXT_READL = 0x38

def readl(addr, n):
    p.write32(BASE + CMD, (EXT_READL | (n - 1)) | SID << 8 | addr << 16 | 1 << 15)
    for _ in range(1000):
        if not p.read32(BASE + STATUS) & RX_EMPTY:
            break
    else:
        raise Exception("no reply")
    hdr = p.read32(BASE + REPLY)
    data = b""
    while len(data) < n:
        data += p.read32(BASE + REPLY).to_bytes(4, "little")
    extra = not p.read32(BASE + STATUS) & RX_EMPTY
    print(f"  readl {addr:#06x}/{n}: hdr {hdr:#010x} data {data[:n].hex()} extra={extra}", flush=True)
    return int.from_bytes(data[:n], "little")

print(f"status {p.read32(BASE + STATUS):#x}")
for _ in range(2):
    cnt = readl(0x2002, 6)
    off = readl(0x2100, 6)
    if off & (1 << 47):
        off -= 1 << 48
    t = (cnt + 2 * off) >> 16
    print(f"counter {cnt:#x} ({cnt / 65536:.1f} s)  offset {off:#x}  -> unix {t} = "
          f"{time.strftime('%Y-%m-%d %H:%M:%S', time.gmtime(t))} UTC; host {int(time.time())}", flush=True)
    time.sleep(1)
