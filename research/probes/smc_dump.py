#!/usr/bin/env python3
# Read-only: dump every SMC key (name, type, size, value) from the proxy, to
# find the key that records why the Mac last reset (macOS "Previous shutdown
# cause"). Run once after a clean reboot and once right after a failed test,
# then diff the two files.
# Usage: smc_dump.py OUTFILE
import sys, struct
from m1n1.setup import *
from m1n1.fw.smc import SMCClient

out = open(sys.argv[1], "w")
WDT_COUNT, WDT_ALARM, WDT_CTL = 0x10, 0x14, 0x1c
wdt = u.adt["/arm-io/wdt"].get_reg(0)[0]
p.write32(wdt + WDT_ALARM, 300 * 24_000_000); p.write32(wdt + WDT_COUNT, 0); p.write32(wdt + WDT_CTL, 4)

# Same calls as proxyclient/experiments/smc.py.
smc = SMCClient(u, u.adt["arm-io/smc"].get_reg(0)[0])
smc.start()
smc.start_ep(0x20)
smc.verbose = 0
smcep = smc.epmap[0x20]
n = smcep.read32b("#KEY")
print(f"{n} keys")
for i in range(n):
    try:
        name = smcep.get_key_by_index(i)
        size, typ, flags = smcep.get_key_info(name)
    except Exception as e:
        out.write(f"#{i} error {e}\n")
        continue
    val = "-"
    if flags & 0x80 and 0 < size <= 64:
        try:
            val = smcep.read(name, size).hex()
        except Exception as e:
            val = f"err:{e}"
    out.write(f"{name} {typ} {size} {flags:#x} {val}\n")
out.close()
smc.stop()
p.write32(wdt + WDT_CTL, 0)
print("done")
