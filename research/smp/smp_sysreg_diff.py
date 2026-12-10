#!/usr/bin/env python3
# Which system registers does an M5 (T8142) secondary lose across a deep WFI?
# Through the m1n1 proxy: on one secondary, write patterns into EL1/EL0
# registers that are not live at EL2 (MAIR_EL12 etc.), record the EL2 and
# Apple registers, run a timer-woken WFI, read everything back and print what
# changed. Calls are asynchronous with a result slot (a dead secondary cannot
# wedge the proxy). Secondaries must be startable (run in a proxy window).
# Usage: smp_sysreg_diff.py [cpu]
#   (proxyclient on PYTHONPATH, M1N1DEVICE, USE_CLANG=1 ARCH=aarch64-none-elf)
import sys, time
from m1n1.setup import *
from m1n1.asm import ARMAsm

CPU = int(sys.argv[1], 0) if len(sys.argv) > 1 else 1
WDT_COUNT, WDT_ALARM, WDT_CTL = 0x10, 0x14, 0x1c
SENTINEL = 0xdead0000deadbeef
wdt = u.adt["/arm-io/wdt"].get_reg(0)[0]
p.write32(wdt + WDT_ALARM, 150 * 24_000_000); p.write32(wdt + WDT_COUNT, 0); p.write32(wdt + WDT_CTL, 4)

res = u.malloc(0x100)
code = u.malloc(0x1000)

def on_cpu(src, arg=0, timeout=3.0):
    c = ARMAsm(src + "\nret\n", code)
    iface.writemem(code, c.data)
    p.dc_cvau(code, len(c.data))
    p.ic_ivau(code, len(c.data))
    p.write64(res, SENTINEL)
    p.smp_call(CPU, code, res, arg)
    t0 = time.time()
    while time.time() - t0 < timeout:
        v = p.read64(res)
        if v != SENTINEL:
            return v
        time.sleep(0.01)
    return None

def rd(reg):
    return on_cpu(f"mrs x1, {reg}\nstr x1, [x0]")

def wr(reg, val):
    return on_cpu(f"msr {reg}, x1\nisb\nmov x1, #1\nstr x1, [x0]", val)

WFI = """
stp x29, x30, [sp, #-112]!
stp x19, x20, [sp, #16]
stp x21, x22, [sp, #32]
stp x23, x24, [sp, #48]
stp x25, x26, [sp, #64]
stp x27, x28, [sp, #80]
stp x18, x0, [sp, #96]
mov x19, #0x1234
mov x20, #0x5678
mrs x1, cntfrq_el0
lsr x1, x1, #2
msr cntp_tval_el0, x1
mov x2, #1
msr cntp_ctl_el0, x2
dsb sy
wfi
isb
msr cntp_ctl_el0, xzr
ldp x18, x0, [sp, #96]
orr x1, x19, x20, lsl #16
str x1, [x0]
ldp x19, x20, [sp, #16]
ldp x21, x22, [sp, #32]
ldp x23, x24, [sp, #48]
ldp x25, x26, [sp, #64]
ldp x27, x28, [sp, #80]
ldp x29, x30, [sp], #112
"""

# EL1/EL0 registers that are not live while running at EL2 (E2H): write patterns.
PATTERN = {
    "mair_el12": 0x0123456789abcdef, "amair_el12": 0x1111222233334444,
    "tcr_el12": 0x00000000b5193519, "ttbr0_el12": 0x0000000800001000,
    "ttbr1_el12": 0x0000000900002000, "vbar_el12": 0xffff000012345000,
    "contextidr_el12": 0x0000000000005a5a, "cntkctl_el12": 0x00000000000000ff,
    "cpacr_el12": 0x0000000000300000, "afsr0_el12": 0x0000000000000011,
    "tpidr_el0": 0x1234123412341234, "tpidrro_el0": 0x5678567856785678,
    "tpidr_el1": 0x9abc9abc9abc9abc, "sp_el1": 0x0000000700007000,
    "mdscr_el1": 0x0000000000008000, "cntv_cval_el0": 0x00000000abcdef01,
}
# Registers to record as they are (live EL2 state and Apple registers).
OBSERVE = [
    "sctlr_el12", "sctlr_el2", "hcr_el2", "tcr_el2", "mair_el2", "ttbr0_el2", "ttbr1_el2",
    "vbar_el2", "tpidr_el2", "cnthctl_el2", "cptr_el2", "hstr_el2", "hacr_el2", "mdcr_el2",
    "vtcr_el2", "vttbr_el2", "cntvoff_el2", "actlr_el2", "actlr_el1", "cntkctl_el1",
    "sp_el0", "daif", "currentel",
    "s3_4_c15_c10_4",  # SIQ_CFG_EL1
    "s3_5_c15_c5_0",   # CYC_OVRD
    "s3_1_c15_c0_0",   # PMCR0
    "s3_7_c15_c0_4",   # UPMCR0
    "s3_0_c11_c0_0", "s3_0_c11_c0_1", "s3_0_c11_c0_2", "s3_0_c11_c0_3",  # CTRR C/D LWR/UPR
    "s3_0_c11_c1_4", "s3_0_c11_c1_5",  # CTRR C/D CTL
    "s3_4_c15_c0_4",   # APCTL_EL1
    "s3_6_c15_c1_0",   # SPRR_CONFIG_EL1 (the SPRR_PERM/GXF_CONFIG reads trap on T8142: the Mac resets)
]

p.smp_start_secondaries()
print(f"alive: {[i for i in range(16) if p.smp_is_alive(i)]}")
print(f"sanity: {on_cpu('mov x1, #0x42; str x1, [x0]')}")

before = {}
for reg, val in PATTERN.items():
    r = wr(reg, val)
    before[reg] = rd(reg)
    tag = "" if before[reg] == val else f"  (write did not take: {before[reg]:#x})" if before[reg] is not None else "  (no completion)"
    print(f"set  {reg:16s} = {val:#018x}{tag}", flush=True)
for reg in OBSERVE:
    before[reg] = rd(reg)
    print(f"read {reg:16s} = {'None' if before[reg] is None else f'{before[reg]:#018x}'}", flush=True)

r = on_cpu(WFI)
print(f"WFI: x20<<16|x19 = {'None' if r is None else hex(r)} ({'preserved' if r == 0x56781234 else 'LOST'})", flush=True)

print("=== after WFI (only changes):")
changes = 0
for reg in list(PATTERN) + OBSERVE:
    a = rd(reg)
    if a != before[reg]:
        changes += 1
        print(f"CHANGED {reg:16s}: {'None' if before[reg] is None else f'{before[reg]:#018x}'} -> {'None' if a is None else f'{a:#018x}'}")
print(f"{changes} register(s) changed")
p.write32(wdt + WDT_CTL, 0)
