#!/usr/bin/env python3
# Read-only: SPRR/GXF config on the boot CPU and on freshly started secondaries
# (as FreeBSD gets them: m1n1 never runs mmu_init_sprr on secondaries in the
# kboot path). Only the CONFIG registers are read; reading SPRR_PERM wedged a
# core once. One register per asynchronous call.
# Usage: smp_sprr_state.py
import time
from m1n1.setup import *
from m1n1.asm import ARMAsm

WDT_COUNT, WDT_ALARM, WDT_CTL = 0x10, 0x14, 0x1c
SENTINEL = 0xdead0000deadbeef
wdt = u.adt["/arm-io/wdt"].get_reg(0)[0]
p.write32(wdt + WDT_ALARM, 150 * 24_000_000); p.write32(wdt + WDT_COUNT, 0); p.write32(wdt + WDT_CTL, 4)

REGS = [("SPRR_CONFIG", "s3_6_c15_c1_0"), ("GXF_CONFIG", "s3_6_c15_c1_2"), ("SCTLR_EL2", "s3_4_c1_c0_0")]
res = u.malloc(0x100)
code = u.malloc(0x1000)
p.smp_start_secondaries()
for name, enc in REGS:
    print(f"boot cpu {name:12s} {u.mrs(enc):#018x}")
for cpu in (1, 7):          # an E core and a P core
    for name, enc in REGS:
        c = ARMAsm(f"mrs x1, {enc}\nstr x1, [x0, #8]\nmov x1, #1\nstr x1, [x0]\nret\n", code)
        iface.writemem(code, c.data)
        p.dc_cvau(code, len(c.data)); p.ic_ivau(code, len(c.data))
        p.write64(res, SENTINEL)
        p.smp_call(cpu, code, res)
        t0 = time.time()
        while p.read64(res) == SENTINEL and time.time() - t0 < 2:
            time.sleep(0.01)
        v = p.read64(res)
        print(f"cpu{cpu} {name:12s} " + ("no answer" if v == SENTINEL else f"{p.read64(res + 8):#018x}"))
p.write32(wdt + WDT_CTL, 0)
print("done")
