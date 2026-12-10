#!/usr/bin/env python3
# Native FreeBSD resets the M5 ~10-15 s after it takes over the secondaries,
# while they are still parked; m1n1-parked secondaries live for minutes.
# Reproduce from the proxy: on every secondary apply part of FreeBSD's AP
# entry (locore enter_kernel_el, VHE path), then spin forever with interrupts
# masked, and see whether the Mac survives HOLD seconds.
# Usage: smp_park_test.py MODE [HOLD]
#   MODE plain: spin only (baseline)
#        el2:   FreeBSD's EL2 register setup, then spin
#        show:  print the EL2 registers m1n1 leaves on CPU 1, then exit
import sys, time
from m1n1.setup import *
from m1n1.asm import ARMAsm

MODE = sys.argv[1]
HOLD = int(sys.argv[2]) if len(sys.argv) > 2 else 60
WDT_COUNT, WDT_ALARM, WDT_CTL = 0x10, 0x14, 0x1c
SENTINEL = 0xdead0000deadbeef
wdt = u.adt["/arm-io/wdt"].get_reg(0)[0]
p.write32(wdt + WDT_ALARM, (HOLD + 90) * 24_000_000)
p.write32(wdt + WDT_COUNT, 0); p.write32(wdt + WDT_CTL, 4)

REGS = ["hcr_el2", "cnthctl_el2", "cptr_el2", "s3_4_c1_c2_2", "hstr_el2",
        "cntvoff_el2", "vttbr_el2", "sctlr_el2", "s3_5_c1_c0_0"]

# FreeBSD locore.S enter_kernel_el, VHE path (sctlr_el2 is left alone: m1n1
# is running on it; FreeBSD turns its MMU back on right after).
HCR = (1 << 31) | (1 << 40) | (1 << 41) | (1 << 34) | (1 << 27)
EL2 = f"""
ldr x2, ={HCR:#x}
msr hcr_el2, x2
isb
ldr x2, =0x30500800
msr s3_5_c1_c0_0, x2
msr cptr_el2, xzr
ldr x2, ={(1 << 10) | (1 << 11):#x}
msr cnthctl_el2, x2
msr s3_4_c1_c2_2, xzr
isb
msr hstr_el2, xzr
msr cntvoff_el2, xzr
msr vttbr_el2, xzr
isb
"""
SPIN = """
msr daifset, #0xf
mov x1, #1
str x1, [x0]
dsb sy
1: b 1b
"""

code = u.malloc(0x1000)
res = u.malloc(0x1000)

def load(src):
    c = ARMAsm(src, code)
    iface.writemem(code, c.data)
    p.dc_cvau(code, len(c.data)); p.ic_ivau(code, len(c.data))

p.smp_start_secondaries()
cpus = [i for i in range(1, 16) if p.smp_is_alive(i)] if hasattr(p, "smp_is_alive") else list(range(1, 10))

if MODE == "show":
    load("".join(f"mrs x1, {r}\nstr x1, [x0, #{8 * i}]\n" for i, r in enumerate(REGS)) +
         "mov x1, #1\nstr x1, [x0, #0x100]\nret\n")
    p.write64(res + 0x100, SENTINEL)
    p.smp_call(1, code, res)
    time.sleep(0.5)
    for i, r in enumerate(REGS):
        print(f"{r:16s} {p.read64(res + 8 * i):#018x}")
    p.write32(wdt + WDT_CTL, 0)
    sys.exit(0)

load((EL2 if MODE == "el2" else "") + SPIN)
for cpu in cpus:
    slot = res + 8 * cpu
    p.write64(slot, SENTINEL)
    p.smp_call(cpu, code, slot)
time.sleep(0.5)
parked = [cpu for cpu in cpus if p.read64(res + 8 * cpu) == 1]
print(f"MODE {MODE}: parked CPUs {parked} (of {cpus})")
t0 = time.time()
try:
    while time.time() - t0 < HOLD:
        p.read32(wdt + WDT_COUNT)
        time.sleep(1)
    print(f"RESULT {MODE}: survived {HOLD} s")
except Exception as e:
    print(f"RESULT {MODE}: proxy lost after {time.time() - t0:.1f} s ({e})")
    sys.exit(1)
# Let the WDT reboot the Mac out of this state.
p.write32(wdt + WDT_ALARM, 24_000_000); p.write32(wdt + WDT_COUNT, 0)
