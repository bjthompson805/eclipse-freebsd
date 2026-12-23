#!/usr/bin/env python3
# Read CTRR C/D (LWR, UPR, CTL; the EL1 encodings smp_sysreg_diff.py reads
# safely) on every CPU, to see which cores have which protected ranges.
# Asynchronous calls with a result slot; watchdog armed.
import time
from m1n1.setup import *
from m1n1.asm import ARMAsm

REGS = [("C_LWR", "s3_0_c11_c0_0"), ("C_UPR", "s3_0_c11_c0_1"), ("D_LWR", "s3_0_c11_c0_2"),
        ("D_UPR", "s3_0_c11_c0_3"), ("C_CTL", "s3_0_c11_c1_4"), ("D_CTL", "s3_0_c11_c1_5")]
WDT_COUNT, WDT_ALARM, WDT_CTL = 0x10, 0x14, 0x1c
SENTINEL = 0xdead0000deadbeef
wdt = u.adt["/arm-io/wdt"].get_reg(0)[0]
p.write32(wdt + WDT_ALARM, 150 * 24_000_000); p.write32(wdt + WDT_COUNT, 0); p.write32(wdt + WDT_CTL, 4)

res = u.malloc(0x100)
code = u.malloc(0x1000)
src = "".join(f"mrs x2, {enc}\nstr x2, [x0, #{8 * (i + 1)}]\n" for i, (_, enc) in enumerate(REGS))
src += "mov x2, #1\nstr x2, [x0]\nret\n"
c = ARMAsm(src, code)
iface.writemem(code, c.data)
p.dc_cvau(code, len(c.data)); p.ic_ivau(code, len(c.data))

p.smp_start_secondaries()
boot = [i for i in range(10) if not p.smp_is_alive(i)]
print(f"boot/not-alive cpus: {boot}")
for cpu in range(10):
    name = u.adt[f"/cpus/cpu{cpu}"].name
    for i in range(8):
        p.write64(res + 8 * i, SENTINEL)
    if cpu in boot:
        vals = [u.mrs(enc) for _, enc in REGS]
    else:
        p.smp_call(cpu, code, res)
        t0 = time.time()
        while p.read64(res) == SENTINEL and time.time() - t0 < 3:
            time.sleep(0.01)
        if p.read64(res) == SENTINEL:
            print(f"cpu{cpu}: no answer")
            break
        vals = [p.read64(res + 8 * (i + 1)) for i in range(len(REGS))]
    print(f"cpu{cpu} ({name}): " + " ".join(f"{n}={v:#x}" for (n, _), v in zip(REGS, vals)))
p.write32(wdt + WDT_CTL, 0)
print("done")
