#!/usr/bin/env python3
# Read-only: DCZID_EL0 (DC ZVA block size) and CTR_EL0 (cache line sizes) on the
# boot CPU and on secondaries, to spot E/P differences.
import time
from m1n1.setup import *
from m1n1.asm import ARMAsm
SENT = 0xdead0000deadbeef
REGS = [("DCZID_EL0", "s3_3_c0_c0_7"), ("CTR_EL0", "s3_3_c0_c0_1"), ("MIDR", "s3_0_c0_c0_0"),
        ("ID_AA64ISAR2", "s3_0_c0_c6_2"), ("ID_AA64PFR1", "s3_0_c0_c4_1")]
res = u.malloc(0x100); code = u.malloc(0x1000)
p.smp_start_secondaries()
print("boot   " + " ".join(f"{n}={u.mrs(e):#x}" for n, e in REGS))
for cpu in (1, 2, 7, 8):
    vals = []
    for n, e in REGS:
        c = ARMAsm(f"mrs x1, {e}\nstr x1, [x0, #8]\nmov x1, #1\nstr x1, [x0]\nret\n", code)
        iface.writemem(code, c.data); p.dc_cvau(code, len(c.data)); p.ic_ivau(code, len(c.data))
        p.write64(res, SENT); p.smp_call(cpu, code, res)
        t0 = time.time()
        while p.read64(res) == SENT and time.time() - t0 < 2: time.sleep(0.01)
        vals.append(f"{n}={p.read64(res + 8):#x}" if p.read64(res) != SENT else f"{n}=?")
    print(f"cpu{cpu}   " + " ".join(vals))
