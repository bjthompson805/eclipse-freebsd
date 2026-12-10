#!/usr/bin/env python3
# Start secondaries, then call m1n1's own smp_id() on a few of them (MMU-off secondaries
# executing in-image text). Usage: smp_call_probe.py <smp_id offset hex>
import sys, threading
from m1n1.setup import *
off = int(sys.argv[1], 16)
p.smp_start_secondaries()
for c in (0, 5, 7, 9):
    res = {}
    def go():
        try:
            res["v"] = p.smp_call_sync(c, u.base + off)
        except Exception as e:
            res["e"] = e
    t = threading.Thread(target=go, daemon=True); t.start(); t.join(10)
    print(f"cpu{c}: {res if res else 'TIMEOUT'}", flush=True)
    if not res:
        break
p.reboot()
