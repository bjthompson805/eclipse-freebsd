#!/usr/bin/env python3
# M5 secondary: read a peripheral register immediately after a timer-woken WFI,
# inside the same code on that CPU (m1n1 context, MMU off, EL2). Resets the Mac
# if a just-woken core cannot reach peripherals yet. Asynchronous call with a
# result slot so a dead core cannot wedge the proxy.
# Usage: smp_wfi_imm.py [cpu] [pa] [delay_loops]
import struct, sys, time
from m1n1.setup import *
from m1n1.asm import ARMAsm

CPU = int(sys.argv[1], 0) if len(sys.argv) > 1 else 1
PA = int(sys.argv[2], 0) if len(sys.argv) > 2 else 0x40228c120
LOOPS = int(sys.argv[3], 0) if len(sys.argv) > 3 else 0
# MODE: "loops" (spin LOOPS iterations after the wake), "wfe" (sevl; wfe after the
# wake), "aic" (read the AIC's CAP0 register first), then read PA.
MODE = sys.argv[4] if len(sys.argv) > 4 else "loops"
AIC_CAP0 = 0x381000004
EXTRA = {"loops": "", "wfe": "sevl\nwfe\n",
         "aic": f"movz x5, #{AIC_CAP0 & 0xffff}\nmovk x5, #{(AIC_CAP0 >> 16) & 0xffff}, lsl #16\n"
                f"movk x5, #{(AIC_CAP0 >> 32) & 0xffff}, lsl #32\nldr w6, [x5]\n",
         # Real WFE wait: loop in WFE until the host sets the flag word (slot+8).
         "flag": "ldr x9, [sp, #104]\nadd x9, x9, #8\n3:\nwfe\nldr x7, [x9]\ncbz x7, 3b\n",
         # Same wait without WFE: spin on the flag word.
         "spinflag": "ldr x9, [sp, #104]\nadd x9, x9, #8\n3:\nldr x7, [x9]\ncbz x7, 3b\n",
         # Real WFE wait of LOOPS microseconds using WFET (FEAT_WFxT; .inst = wfet x4).
         "wfet": f"mrs x4, cntfrq_el0\nmovz x5, #{LOOPS & 0xffff}\nmovk x5, #{(LOOPS >> 16) & 0xffff}, lsl #16\n"
                 "mul x4, x4, x5\nmovz x5, #0x4240\nmovk x5, #0xf, lsl #16\nudiv x4, x4, x5\nmrs x6, cntvct_el0\nadd x4, x4, x6\n"
                 ".inst 0xd5031004\n",
         # Real WFE wait until the host sets the flag and sends SEV (smp_set_wfe_mode).
         "wfesev": "ldr x9, [sp, #104]\nadd x9, x9, #8\n3:\nwfe\nldr x7, [x9]\ncbz x7, 3b\n",
         # What m1n1's dispatcher does before a separate read call survives:
         "store": "ldr x9, [sp, #104]\nstr x9, [x9, #16]\n",       # a RAM store first
         "dmb": "dmb sy\n",                                        # a barrier first
         "dsb": "dsb sy\nisb\n",
         "ramread": "ldr x9, [sp, #104]\nldr x7, [x9, #16]\n",       # a RAM load first
         # A completed RAM store first (the dispatcher's stores drain during its WFE wait).
         "storedsb": "ldr x9, [sp, #104]\nstr x9, [x9, #16]\ndsb sy\n",
         # A completed store to the AIC instead (a harmless write: IPI mask clear of nothing).
         "ramstore2": "ldr x9, [sp, #104]\nstr x9, [x9, #16]\nstr x9, [x9, #24]\ndsb sy\nisb\n",
         # Restore x18-x30 from the stack (frame kept) before the read.
         "restoreregs": """
ldp x18, x0, [sp, #96]
ldp x19, x20, [sp, #16]
ldp x21, x22, [sp, #32]
ldp x23, x24, [sp, #48]
ldp x25, x26, [sp, #64]
ldp x27, x28, [sp, #80]
ldp x29, x30, [sp]
""",
         # Restore, then call a routine (indirect branch + return) that does the read.
         "blread": """
ldp x18, x0, [sp, #96]
ldp x19, x20, [sp, #16]
ldp x21, x22, [sp, #32]
ldp x23, x24, [sp, #48]
ldp x25, x26, [sp, #64]
ldp x27, x28, [sp, #80]
ldp x29, x30, [sp]
adr x10, 5f
blr x10
b 6f
5:
ldr w1, [x3]
ret
6:
""",
         # xnu reads its cluster's CPM (cpm-impl-reg) +0x18 ~25 times/s: read the E
         # cluster's (0x210e40000) after the wake, once or polled until it reads 0.
         # m1n1's dispatcher acks its wake IPI (fast IPI: IPI_SR_EL1 = 1) before a call.
         "ipisr": "mov x7, #1\nmsr s3_5_c15_c1_1, x7\nisb\n",
         # No timer: the host wakes the WFI with a fast IPI, then the stub acks it.
         "ipiwake": "mov x7, #1\nmsr s3_5_c15_c1_1, x7\nisb\n",
         # The smp_wfi_seq path inside one stub: timer WFI, then an IPI-woken WFI + ack.
         "twowfi": "dsb sy\nwfi\nisb\nmov x7, #1\nmsr s3_5_c15_c1_1, x7\nisb\n",
         # The WFI executed by m1n1's own _deep_wfi_helper (x2), IPI wake + ack.
         "m1n1wfi": "mov x7, #1\nmsr s3_5_c15_c1_1, x7\nisb\n",
         # Same IPI wake without the ack.
         "ipinoack": "",
         "cpmread": "movz x5, #0x0018\nmovk x5, #0x0e40, lsl #16\nmovk x5, #0x2, lsl #32\nldr x7, [x5]\n",
         "cpmpoll": "movz x5, #0x0018\nmovk x5, #0x0e40, lsl #16\nmovk x5, #0x2, lsl #32\n"
                    "movz x8, #0x4240\nmovk x8, #0xf, lsl #16\n3:\nldr x7, [x5]\nsub x8, x8, #1\ncbz x8, 4f\ncbnz x7, 3b\n4:\n",
         # Imitate the dispatcher path that survives: restore the saved registers,
         # store a result, dmb, clear a target word, dmb, loop {store, mrs daif, wfe,
         # isb, dmb, load flag}, then an indirect call to a routine that does the read.
         "imitate": """
ldp x18, x0, [sp, #96]
ldp x19, x20, [sp, #16]
ldp x21, x22, [sp, #32]
ldp x23, x24, [sp, #48]
ldp x25, x26, [sp, #64]
ldp x27, x28, [sp, #80]
ldp x29, x30, [sp]
str x1, [x0, #0x80]
dmb sy
str xzr, [x0, #0x88]
dmb sy
add x9, x0, #8
3:
ldr x7, [x0, #0x90]
add x7, x7, #1
str x7, [x0, #0x90]
mrs x7, daif
wfe
isb
dmb sy
ldr x7, [x9]
cbz x7, 3b
adr x10, 5f
blr x10
b 6f
5:
ldr w1, [x3]
ret
6:
"""}[MODE]
# The WFI itself lasts 250 ms: set the flag (and send SEV) only after the wake.
FLAG_DELAY = 0.5
WDT_COUNT, WDT_ALARM, WDT_CTL = 0x10, 0x14, 0x1c
SENTINEL = 0xdead0000deadbeef
wdt = u.adt["/arm-io/wdt"].get_reg(0)[0]
p.write32(wdt + WDT_ALARM, 150 * 24_000_000); p.write32(wdt + WDT_COUNT, 0); p.write32(wdt + WDT_CTL, 4)
res = u.malloc(0x100)
code = u.malloc(0x1000)

def on_cpu(src, arg=0, timeout=3.0):
    c = ARMAsm(src + "\nret\n", code)
    iface.writemem(code, c.data)
    p.dc_cvau(code, len(c.data)); p.ic_ivau(code, len(c.data))
    p.write64(res, SENTINEL)
    p.write64(res + 8, 0)
    p.smp_call(CPU, code, res, arg, HELPER)
    if MODE in ("ipiwake", "ipinoack", "twowfi", "m1n1wfi") and "wfi" in src:
        time.sleep(FLAG_DELAY)
        # IPI_RR_GLOBAL_EL1 on the proxy CPU: Aff0 | Aff1 << 16 of the target.
        mpidr = CPU_MPIDR[CPU]
        u.msr((3, 5, 15, 0, 1), (mpidr & 0xff) | ((mpidr & 0xff00) << 8))
    if MODE in ("flag", "spinflag", "wfesev", "imitate") and "wfi" in src:
        time.sleep(FLAG_DELAY)
        p.write64(res + 8, 1)
        p.dc_cvac(res + 8, 8)
        if MODE in ("wfesev", "imitate"):
            p.smp_set_wfe_mode(1)      # executes SEV on the proxy CPU
    t0 = time.time()
    while time.time() - t0 < timeout:
        v = p.read64(res)
        if v != SENTINEL:
            return v
        time.sleep(0.01)
    return None

HELPER = 0
if MODE == "m1n1wfi":
    # Find _deep_wfi_helper (stp x18-x30; wfi; ldp...; ret) in the running m1n1.
    pat = struct.pack("<16I", 0xa9bf03fe, 0xa9bf77fc, 0xa9bf6ffa, 0xa9bf67f8, 0xa9bf5ff6,
                      0xa9bf57f4, 0xa9bf4ff2, 0xd503207f, 0xa8c14ff2, 0xa8c157f4, 0xa8c15ff6,
                      0xa8c167f8, 0xa8c16ffa, 0xa8c177fc, 0xa8c103fe, 0xd65f03c0)
    base = p.get_base()
    img = iface.readmem(base, 0x200000)
    off = img.find(pat)
    assert off >= 0 and off % 4 == 0, "no _deep_wfi_helper in the running m1n1"
    HELPER = base + off
    print(f"_deep_wfi_helper at {HELPER:#x} (base {base:#x} + {off:#x})")
WFI_INSN = "blr x2" if MODE == "m1n1wfi" else "wfi"
TIMER_ON = "" if MODE in ("ipiwake", "ipinoack", "m1n1wfi") else """
mrs x1, cntfrq_el0
lsr x1, x1, #2
msr cntp_tval_el0, x1
mov x2, #1
msr cntp_ctl_el0, x2"""
# The WFI clears every general register (x0-x30; smp_wfi_regs.py), so the
# PA is kept on the stack and reloaded after the wake.
STUB = f"""
stp x29, x30, [sp, #-128]!
stp x19, x20, [sp, #16]
stp x21, x22, [sp, #32]
stp x23, x24, [sp, #48]
stp x25, x26, [sp, #64]
stp x27, x28, [sp, #80]
stp x18, x0, [sp, #96]
str x1, [sp, #112]
{TIMER_ON}
dsb sy
{WFI_INSN} // wfi
isb
ldr x3, [sp, #112]
msr cntp_ctl_el0, xzr
movz x4, #{LOOPS & 0xffff}
movk x4, #{(LOOPS >> 16) & 0xffff}, lsl #16
1:
cbz x4, 2f
sub x4, x4, #1
b 1b
2:
{EXTRA}
ldr w1, [x3]
ldp x18, x0, [sp, #96]
str x1, [x0]
ldp x19, x20, [sp, #16]
ldp x21, x22, [sp, #32]
ldp x23, x24, [sp, #48]
ldp x25, x26, [sp, #64]
ldp x27, x28, [sp, #80]
ldp x29, x30, [sp], #128
"""

p.smp_start_secondaries()
print(f"alive: {[i for i in range(16) if p.smp_is_alive(i)]}")
# MPIDRs in m1n1's CPU order (/cpus/cpuN reg = cluster << 8 | core).
CPU_MPIDR = [u.adt[f"/cpus/cpu{i}"].reg for i in range(10)]
PG_E, PG_P = 0x380724000, 0x380724060
CPM_E, CPM_P = 0x210e40000, 0x211e40000   # cpm-impl-reg of cpu0 (E) and cpu6 (P)
PRE = sys.argv[5] if len(sys.argv) > 5 else ""
if PRE == "clear":
    p.write32(PG_E, p.read32(PG_E) & ~(1 << 31))
if PRE == "cpminit":
    # The writes AppleT8142PMGR makes to its cluster's CPM at boot (macos-hv-idle1 trace).
    for off, val in ((0x4180, 0), (0x4188, 0), (0x4190, -1), (0x4198, -1), (0x41a0, -1),
                     (0x41a8, -1), (0x41b0, 0x6665), (0x41b8, 0), (0x4180, 3)):
        p.write64(CPM_E + off, val & 0xffffffffffffffff)
print(f"power-gate words: E {p.read32(PG_E):#x} P {p.read32(PG_P):#x}")
for name, base in (("E", CPM_E), ("P", CPM_P)):
    regs = " ".join(f"+{o:#x}={p.read64(base + o):#x}" for o in
                    (0x18, 0x4100, 0x4180, 0x4188, 0x4190, 0x41b0, 0x41b8, 0x4248))
    print(f"CPM {name} {base:#x}: {regs}")
print(f"CPU {CPU}: read {PA:#x} before any WFI: {on_cpu('ldr w1, [x1]; str x1, [x0]', PA):#x}")
for i in range(3):
    print(f"CPU {CPU}: WFI then read {PA:#x} after {LOOPS} loops...", flush=True)
    v = on_cpu(STUB, PA, timeout=5.0)
    print(f"  -> {'None' if v is None else hex(v)}", flush=True)
    if v is None:
        print("  stub did not complete; not calling the busy CPU again")
        break
p.write32(wdt + WDT_CTL, 0)
print("done")
