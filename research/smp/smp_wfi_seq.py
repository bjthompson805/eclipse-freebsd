#!/usr/bin/env python3
# Replicate the one M5 secondary sequence that survived a peripheral read after
# a deep WFI (smp_wfi_probe.py): the WFI runs as its own m1n1 call, the CPU
# returns to m1n1's WFE dispatcher, and a *separate* call does the read. Knobs
# bisect what matters. Each surviving step is free; a reset costs a reboot.
# Usage: smp_wfi_seq.py [cpu] [pa] [sync|async] [n_wfi] [gap_s]
import sys, time
from m1n1.setup import *
from m1n1.asm import ARMAsm

CPU = int(sys.argv[1], 0) if len(sys.argv) > 1 else 1
PA = int(sys.argv[2], 0) if len(sys.argv) > 2 else 0x40228c120
SYNC = (sys.argv[3] if len(sys.argv) > 3 else "sync") == "sync"
NWFI = int(sys.argv[4]) if len(sys.argv) > 4 else 1
GAP = float(sys.argv[5]) if len(sys.argv) > 5 else 0.0
# "samebuf": put the READ routine in the WFI stub's own code buffer (+0x800).
SAMEBUF = len(sys.argv) > 6 and sys.argv[6] == "samebuf"
WDT_COUNT, WDT_ALARM, WDT_CTL = 0x10, 0x14, 0x1c
SENTINEL = 0xdead0000deadbeef
wdt = u.adt["/arm-io/wdt"].get_reg(0)[0]
p.write32(wdt + WDT_ALARM, 150 * 24_000_000); p.write32(wdt + WDT_COUNT, 0); p.write32(wdt + WDT_CTL, 4)
res = u.malloc(0x100)

def load(src, buf=None):
    buf = buf or u.malloc(0x1000)
    c = ARMAsm(src + "\nret\n", buf)
    iface.writemem(buf, c.data)
    p.dc_cvau(buf, len(c.data)); p.ic_ivau(buf, len(c.data))
    return buf

def call(buf, arg=0, timeout=5.0):
    if SYNC:
        return p.smp_call_sync(CPU, buf, res, arg)
    p.write64(res, SENTINEL)
    p.smp_call(CPU, buf, res, arg)
    t0 = time.time()
    while time.time() - t0 < timeout:
        v = p.read64(res)
        if v != SENTINEL:
            return v
        time.sleep(0.005)
    return None

WFI = load("""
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
mov x0, x1
ldp x19, x20, [sp, #16]
ldp x21, x22, [sp, #32]
ldp x23, x24, [sp, #48]
ldp x25, x26, [sp, #64]
ldp x27, x28, [sp, #80]
ldp x29, x30, [sp], #112
""")
READ = load("ldr w1, [x1]\nstr x1, [x0]\nmov x0, x1", WFI + 0x800 if SAMEBUF else None)

p.smp_start_secondaries()
print(f"alive: {[i for i in range(16) if p.smp_is_alive(i)]}  mode {'sync' if SYNC else 'async'} nwfi {NWFI} gap {GAP}s")
v = call(READ, PA)
print(f"CPU {CPU}: read {PA:#x} before WFI: {'None' if v is None else hex(v)}", flush=True)
for i in range(NWFI):
    t0 = time.time()
    v = call(WFI)
    print(f"  WFI {i + 1}: markers {'None' if v is None else hex(v)} ({time.time() - t0:.2f}s)", flush=True)
    if v is None:
        print("  no completion"); sys.exit(1)
if GAP:
    time.sleep(GAP)
print(f"CPU {CPU}: separate read of {PA:#x} after the WFI(s)...", flush=True)
v = call(READ, PA)
print(f"  -> {'None' if v is None else hex(v)}: survived", flush=True)
p.write32(wdt + WDT_CTL, 0)
print("done")
