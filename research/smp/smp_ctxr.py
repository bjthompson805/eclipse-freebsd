#!/usr/bin/env python3
# Read every CTRR/CTXR range register m1n1 knows (cpu_regs.h "M4 CTRR/CTXR"
# and the per-cluster ACC_ copies) on one secondary and on the boot CPU, one
# register per asynchronous call (a register that faults only loses that call).
# Usage: smp_ctxr.py [cpu]
import sys, time
from m1n1.setup import *
from m1n1.asm import ARMAsm

CPU = int(sys.argv[1], 0) if len(sys.argv) > 1 else 1
WDT_COUNT, WDT_ALARM, WDT_CTL = 0x10, 0x14, 0x1c
SENTINEL = 0xdead0000deadbeef
wdt = u.adt["/arm-io/wdt"].get_reg(0)[0]
p.write32(wdt + WDT_ALARM, 150 * 24_000_000); p.write32(wdt + WDT_COUNT, 0); p.write32(wdt + WDT_CTL, 4)

REGS = [("CTRR_A_LWR", "s3_4_c15_c2_3"), ("CTRR_A_UPR", "s3_4_c15_c2_4"), ("CTRR_B_LWR", "s3_4_c15_c2_0"), ("CTRR_B_UPR", "s3_4_c15_c2_1"),

    ("CTRR_A_CTL", "s3_4_c15_c2_5"), ("CTRR_B_CTL", "s3_4_c15_c2_2"),
    ("CTRR_C_LWR", "s3_0_c11_c0_0"), ("CTRR_C_UPR", "s3_0_c11_c0_1"), ("CTRR_C_CTL", "s3_0_c11_c1_4"),
    ("CTRR_D_LWR", "s3_0_c11_c0_2"), ("CTRR_D_UPR", "s3_0_c11_c0_3"), ("CTRR_D_CTL", "s3_0_c11_c1_5"),
]
for i, x in enumerate("ABCD"):
    lwr = [(2, 2), (2, 4), (2, 6), (3, 0)][i]
    REGS += [(f"CTXR_{x}_LWR", f"s3_0_c11_c{lwr[0]}_{lwr[1]}"),
             (f"CTXR_{x}_UPR", f"s3_0_c11_c{lwr[0]}_{lwr[1] + 1}"),
             (f"CTXR_{x}_CTL", f"s3_0_c11_c5_{2 + i}")]
REGS += [("ACC_CTRR_C_LWR", "s3_0_c11_c6_6"), ("ACC_CTRR_C_UPR", "s3_0_c11_c6_7"),
         ("ACC_CTRR_D_LWR", "s3_0_c11_c7_0"), ("ACC_CTRR_D_UPR", "s3_0_c11_c7_1"),
         ("ACC_CTRR_C_CTL", "s3_0_c11_c8_2"), ("ACC_CTRR_D_CTL", "s3_0_c11_c8_3"),
         ("ACC_CTRR_A_CTL", "s3_4_c15_c11_4"), ("ACC_CTRR_B_CTL", "s3_4_c15_c11_5")]
for i, x in enumerate("ABCD"):
    lwr = [(7, 2), (7, 4), (7, 6), (8, 0)][i]
    REGS += [(f"ACC_CTXR_{x}_LWR", f"s3_0_c11_c{lwr[0]}_{lwr[1]}"),
             (f"ACC_CTXR_{x}_UPR", f"s3_0_c11_c{lwr[0]}_{lwr[1] + 1}"),
             (f"ACC_CTXR_{x}_CTL", f"s3_0_c11_c8_{4 + i}")]

res = u.malloc(0x100)
code = u.malloc(0x1000)
p.smp_start_secondaries()
for name, enc in REGS:
    c = ARMAsm(f"mrs x1, {enc}\nstr x1, [x0, #8]\nmov x1, #1\nstr x1, [x0]\nret\n", code)
    iface.writemem(code, c.data)
    p.dc_cvau(code, len(c.data)); p.ic_ivau(code, len(c.data))
    p.write64(res, SENTINEL)
    p.smp_call(CPU, code, res)
    t0 = time.time()
    while p.read64(res) == SENTINEL and time.time() - t0 < 2:
        time.sleep(0.01)
    if p.read64(res) == SENTINEL:
        print(f"cpu{CPU} {name:16s} ({enc}): no answer (faulted?)")
        break
    print(f"cpu{CPU} {name:16s} {p.read64(res + 8):#018x}")
p.write32(wdt + WDT_CTL, 0)
print("done")
