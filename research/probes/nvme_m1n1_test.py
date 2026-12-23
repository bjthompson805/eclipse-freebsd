#!/usr/bin/env python3
# Bring up the internal SSD with m1n1's own NVMe driver (P_NVME_INIT) and read the first blocks of nsid 1.
from m1n1.setup import *
from m1n1.utils import chexdump

ok = p.nvme_init()
print(f"nvme_init -> {ok}", flush=True)
if ok:
    buf = u.memalign(0x4000, 0x4000)
    for lba in (0, 1):
        r = p.nvme_read(1, lba, buf)
        print(f"nvme_read(1, {lba}) -> {r}", flush=True)
        if r:
            chexdump(iface.readmem(buf, 0x200))
    p.nvme_shutdown()
    print("nvme_shutdown done", flush=True)
