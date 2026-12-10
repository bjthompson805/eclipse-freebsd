#!/usr/bin/env python3
# M5 secondary: which general registers survive a timer-woken WFI? Fills x0-x17
# with markers, WFIs, then stores x0-x17 and sp to a RAM buffer (no peripheral
# access). x18-x30 are known to come back cleared.
# Usage: smp_wfi_regs.py [cpu]
import sys, time
from m1n1.setup import *
from m1n1.asm import ARMAsm

CPU = int(sys.argv[1], 0) if len(sys.argv) > 1 else 1
WDT_COUNT, WDT_ALARM, WDT_CTL = 0x10, 0x14, 0x1c
SENTINEL = 0xdead0000deadbeef
wdt = u.adt["/arm-io/wdt"].get_reg(0)[0]
p.write32(wdt + WDT_ALARM, 150 * 24_000_000); p.write32(wdt + WDT_COUNT, 0); p.write32(wdt + WDT_CTL, 4)
res = u.malloc(0x200)
code = u.malloc(0x1000)

def marker(i):
    return 0xa5a50000_00000000 | (i << 32) | (0x1000 + i)

fill = "".join(f"movz x{i}, #{marker(i) & 0xffff}\nmovk x{i}, #{(marker(i) >> 32) & 0xffff}, lsl #32\n"
               f"movk x{i}, #{(marker(i) >> 48) & 0xffff}, lsl #48\n" for i in range(1, 18))
# x0 = result buffer, kept in x18's stack slot; x0 itself also gets checked.
SRC = f"""
stp x29, x30, [sp, #-112]!
stp x19, x20, [sp, #16]
stp x21, x22, [sp, #32]
stp x23, x24, [sp, #48]
stp x25, x26, [sp, #64]
stp x27, x28, [sp, #80]
stp x18, x0, [sp, #96]
mrs x1, cntfrq_el0
lsr x1, x1, #2
msr cntp_tval_el0, x1
mov x2, #1
msr cntp_ctl_el0, x2
mov x19, sp
str x19, [x0, #0xa0]
{fill}dsb sy
wfi
isb
mov x19, sp
ldr x20, [x19, #104]
stp x0, x1, [x20, #0x10]
stp x2, x3, [x20, #0x20]
stp x4, x5, [x20, #0x30]
stp x6, x7, [x20, #0x40]
stp x8, x9, [x20, #0x50]
stp x10, x11, [x20, #0x60]
stp x12, x13, [x20, #0x70]
stp x14, x15, [x20, #0x80]
stp x16, x17, [x20, #0x90]
str x19, [x20, #0xa8]
msr cntp_ctl_el0, xzr
str x20, [x20]
ldp x18, x0, [sp, #96]
ldp x19, x20, [sp, #16]
ldp x21, x22, [sp, #32]
ldp x23, x24, [sp, #48]
ldp x25, x26, [sp, #64]
ldp x27, x28, [sp, #80]
ldp x29, x30, [sp], #112
ret
"""
c = ARMAsm(SRC, code)
iface.writemem(code, c.data)
p.dc_cvau(code, len(c.data)); p.ic_ivau(code, len(c.data))
p.smp_start_secondaries()
for i in range(0, 0x200, 8):
    p.write64(res + i, SENTINEL)
p.smp_call(CPU, code, res)
t0 = time.time()
while p.read64(res) == SENTINEL and time.time() - t0 < 5:
    time.sleep(0.01)
if p.read64(res) == SENTINEL:
    print("stub did not complete")
else:
    for i in range(18):
        v = p.read64(res + 0x10 + 8 * i)
        want = res if i == 0 else marker(i)
        print(f"x{i:<2} {v:#018x} {'ok' if v == want else 'CHANGED (want %#x)' % want}")
    sp_before, sp_after = p.read64(res + 0xa0), p.read64(res + 0xa8)
    print(f"sp before {sp_before:#x} after {sp_after:#x} {'ok' if sp_before == sp_after else 'CHANGED'}")
p.write32(wdt + WDT_CTL, 0)
print("done")
