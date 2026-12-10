#!/usr/bin/env python3
# M5 (T8142) secondary WFI probe through the m1n1 proxy, no OS involved.
# A secondary that power-gates in WFI comes back with x18-x30 cleared; this
# runs a timer-woken WFI on one CPU with marker values in x19/x20 and reports
# whether they survive, before and after clearing the PMGR cluster power-gate
# word (bit 31: "may power down in WFI"; aurora-silicon/linux
# apple-cluster-pwrgate.c). Optionally reads a peripheral register from that
# CPU after the WFI, which resets the Mac when the core came back broken.
# Calls are asynchronous with a result slot in RAM, so a dead secondary
# cannot wedge the proxy CPU.
# Usage: smp_wfi_probe.py [cpu] [keep|clear|set] [periph_pa] [rx]
#   rx = "alias" (code address | REGION_RX_EL1, default) or "plain"
#   (proxyclient on PYTHONPATH, M1N1DEVICE, USE_CLANG=1 ARCH=aarch64-none-elf)
import sys, time
from m1n1.setup import *
from m1n1.asm import ARMAsm

CPU = int(sys.argv[1], 0) if len(sys.argv) > 1 else 1
MODE = sys.argv[2] if len(sys.argv) > 2 else "keep"
PERIPH = int(sys.argv[3], 0) if len(sys.argv) > 3 and sys.argv[3] != "-" else None
RX = sys.argv[4] if len(sys.argv) > 4 else "alias"

PG_E, PG_P = 0x380724000, 0x380724060        # /arm-io/pmgr reg[34] +0x0 / +0x60
WDT_COUNT, WDT_ALARM, WDT_CTL = 0x10, 0x14, 0x1c
SENTINEL = 0xdead0000deadbeef
wdt = u.adt["/arm-io/wdt"].get_reg(0)[0]

def wdt_arm(secs):
    p.write32(wdt + WDT_ALARM, int(secs * 24_000_000))
    p.write32(wdt + WDT_COUNT, 0)
    p.write32(wdt + WDT_CTL, 4)

def words():
    return p.read32(PG_E), p.read32(PG_P)

res = u.malloc(0x100)
code = u.malloc(0x1000)

def on_cpu(src, arg=0, timeout=3.0):
    """Run src on CPU (x0 = result slot, x1 = arg); return the 64-bit result or None."""
    c = ARMAsm(src + "\nret\n", code)
    iface.writemem(code, c.data)
    p.dc_cvau(code, len(c.data))
    p.ic_ivau(code, len(c.data))
    p.write64(res, SENTINEL)
    addr = code | REGION_RX_EL1 if RX == "alias" else code
    p.smp_call(CPU, addr, res, arg)
    t0 = time.time()
    while time.time() - t0 < timeout:
        v = p.read64(res)
        if v != SENTINEL:
            return v
        time.sleep(0.02)
    return None

# Markers in x19/x20 (callee-saved, cleared by a power-gated WFI); the timer
# wakes the core after 250 ms. x18-x30 are saved around the WFI like FreeBSD does.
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

def wfi_test(n=3):
    out = []
    for _ in range(n):
        t0 = time.time()
        r = on_cpu(WFI)
        if r is None:
            print("  no completion (CPU did not wake or died)", flush=True)
            return False
        out.append(f"{r:#x}/{time.time() - t0:.2f}s")
    ok = all(x.startswith("0x56781234/") for x in out)
    print(f"  CPU {CPU} WFI x20<<16|x19: {' '.join(out)} -> {'PRESERVED' if ok else 'LOST'}", flush=True)
    return ok

wdt_arm(150)
print(f"power-gate words before SMP: E {words()[0]:#x} P {words()[1]:#x}")
p.smp_start_secondaries()
alive = [i for i in range(16) if p.smp_is_alive(i)]
print(f"secondaries alive: {alive}")
print(f"power-gate words after SMP:  E {words()[0]:#x} P {words()[1]:#x}")
r = on_cpu("mov x1, #0x42\nstr x1, [x0]")
print(f"CPU {CPU} sanity call ({RX}): {r if r is None else hex(r)}", flush=True)
if r is None:
    print("secondary calls do not work with this code address; try the other rx mode")
    p.write32(wdt + WDT_CTL, 0)
    sys.exit(1)
print("WFI test as booted:")
wfi_test()

if MODE in ("clear", "set"):
    e = p.read32(PG_E)
    e = (e & ~(1 << 31)) if MODE == "clear" else (e | (1 << 31))
    p.write32(PG_E, e)
    print(f"E word {MODE}: now {p.read32(PG_E):#x}")
    print(f"WFI test after {MODE}:")
    wfi_test()

if PERIPH is not None:
    print(f"CPU {CPU} reads {PERIPH:#x} after its WFIs (a broken core resets the Mac here)...", flush=True)
    v = on_cpu("ldr w1, [x1]\nstr x1, [x0]", PERIPH)
    print(f"  value {v if v is None else hex(v)}: survived")

p.write32(wdt + WDT_CTL, 0)
print("done, watchdog disarmed")
