#!/usr/bin/env python3
# Read-only: Apple IMP-DEF control registers (HID/EHID chicken bits, ACC, CYC)
# on the boot CPU (set up by iBoot) vs cold-started secondaries, to find
# per-core configuration the secondaries lack. Unreadable registers are
# skipped via m1n1's global exception guard and show as '-'.
import os, sys, time, atexit, subprocess
from m1n1.setup import *

def hold_after_reset():
    # If a read resets the Mac, catch the stub's proxy window so it doesn't
    # boot FreeBSD (the next probe can start straight away).
    dev = os.environ.get("M1N1DEVICE", "/dev/cuaU0")
    try:
        iface.dev.close()
    except Exception:
        pass
    t0 = time.time()
    while os.path.exists(dev) and time.time() - t0 < 10:
        time.sleep(0.1)
    while not os.path.exists(dev) and time.time() - t0 < 120:
        time.sleep(0.1)
    r = subprocess.run([sys.executable, "-c", "from m1n1.setup import *; print('held')"],
                       capture_output=True, text=True, timeout=60)
    print("HOLD: Mac kept in the stub proxy" if "held" in r.stdout else "HOLD: failed", flush=True)

def excepthook(t, v, tb):
    sys.__excepthook__(t, v, tb)
    print("link lost; waiting for the stub's window", flush=True)
    hold_after_reset()
sys.excepthook = excepthook
from m1n1.asm import ARMAsm
from m1n1.proxy import GUARD

REGS = [("HID0", "s3_0_c15_c0_0"), ("EHID0", "s3_0_c15_c0_1"), ("HID26", "s3_0_c15_c0_3"),
        ("HID27", "s3_0_c15_c0_4"), ("HID1", "s3_0_c15_c1_0"), ("EHID1", "s3_0_c15_c1_1"),
        ("EHID20", "s3_0_c15_c1_2"), ("HID21", "s3_0_c15_c1_3"), ("HID3", "s3_0_c15_c3_0"),
        ("EHID3", "s3_0_c15_c3_1"), ("HID4", "s3_0_c15_c4_0"), ("EHID4", "s3_0_c15_c4_1"),
        ("HID5", "s3_0_c15_c5_0"), ("HID6", "s3_0_c15_c6_0"), ("HID7", "s3_0_c15_c7_0"),
        ("EHID7", "s3_0_c15_c7_1"), ("HID8", "s3_0_c15_c8_0"), ("HID9", "s3_0_c15_c9_0"),
        ("EHID9", "s3_0_c15_c9_1"), ("HID10", "s3_0_c15_c10_0"), ("EHID10", "s3_0_c15_c10_1"),
        ("HID11", "s3_0_c15_c11_0"), ("EHID11", "s3_0_c15_c11_1"), ("HID18", "s3_0_c15_c11_2"),
        ("EHID18", "s3_0_c15_c11_3"), ("HID12", "s3_0_c15_c12_0"), ("HID13", "s3_0_c15_c14_0"),
        ("HID14", "s3_0_c15_c15_0"), ("HID16", "s3_0_c15_c15_2"),
        ("LSU_ERR_CTL", "s3_3_c15_c1_0"), ("ACC_CFG", "s3_5_c15_c4_0"),
        ("CYC_OVRD", "s3_5_c15_c5_0"), ("ACC_OVRD", "s3_5_c15_c6_0")]
SENT = 0x5e5e5e5e5e5e5e5e
DONE = 0xdead0000deadbeef
CPUS = [7]                                     # P core, same type as the boot CPU

res = u.malloc(0x100)
code = u.malloc(0x1000)
wdt = u.adt["/arm-io/wdt"].get_reg(0)[0]
p.write32(wdt + 0x14, 120 * 24_000_000); p.write32(wdt + 0x10, 0); p.write32(wdt + 0x1c, 4)
p.set_exc_guard(GUARD.SKIP | GUARD.SILENT)

def load(enc, ret_style):
    tail = "ret\n"
    src = f"ldr x1, ={SENT:#x}\nmrs x1, {enc}\nstr x1, [x0, #8]\nmov x1, #1\nstr x1, [x0]\n" + tail
    c = ARMAsm(src, code)
    iface.writemem(code, c.data)
    p.dc_cvau(code, len(c.data)); p.ic_ivau(code, len(c.data))

def fmt(v):
    return "-" if v is None or v == SENT else f"{v:#x}"

# Secondaries: an exception there resets the Mac (m1n1's guard does not cover
# cold secondaries), so they read with their own vectors: on any exception,
# record ESR in x11, step over the faulting instruction and return.
vec = u.memalign(0x800, 0x1000)
vsrc = "".join(".balign 0x80\nmrs x11, esr_el1\nmrs x12, elr_el1\nadd x12, x12, #4\n"
               "msr elr_el1, x12\neret\n" for _ in range(16))
vc = ARMAsm(vsrc, vec)
iface.writemem(vec, vc.data)
p.dc_cvau(vec, len(vc.data)); p.ic_ivau(vec, len(vc.data))
scode = u.malloc(0x1000)

def load_secondary(enc):
    src = f"""
mrs x9, vbar_el1
ldr x10, ={vec:#x}
msr vbar_el1, x10
isb
ldr x1, ={SENT:#x}
mov x11, #0
mrs x1, {enc}
msr vbar_el1, x9
isb
str x1, [x0, #8]
str x11, [x0, #16]
mov x1, #1
str x1, [x0]
ret
"""
    c = ARMAsm(src, scode)
    iface.writemem(scode, c.data)
    p.dc_cvau(scode, len(c.data)); p.ic_ivau(scode, len(c.data))

p.smp_start_secondaries()
rows = []
for name, enc in REGS:
    load(enc, "ret")
    p.write64(res, DONE)
    p.call(code, res)
    vals = [p.read64(res + 8)]
    print(f"{name}: boot {fmt(vals[0])}", flush=True)
    # An exception on a cold secondary resets the Mac (the guard doesn't help
    # there): only read on a secondary what the boot CPU could read.
    if vals[0] == SENT:
        vals += [None] * len(CPUS)
        rows.append((name, vals))
        continue
    load_secondary(enc)
    for cpu in CPUS:
        print(f"  reading {name} on cpu{cpu} ...", flush=True)
        p.write64(res, DONE)
        p.smp_call(cpu, scode, res)
        t0 = time.time()
        while p.read64(res) == DONE and time.time() - t0 < 2:
            time.sleep(0.01)
        if p.read64(res) == DONE:
            vals.append(None)
        else:
            esr = p.read64(res + 16)
            vals.append(p.read64(res + 8))
            if esr:
                print(f"  {name} on cpu{cpu}: TRAPPED, ESR {esr:#x} (EC {esr >> 26:#x})",
                      flush=True)
    rows.append((name, vals))
p.set_exc_guard(GUARD.OFF)
p.write32(wdt + 0x1c, 0)

print(f"{'reg':12s} {'boot (P)':>20s} {'cpu7 (P)':>20s}")
for name, vals in rows:
    mark = "  <== boot != cpu7" if fmt(vals[0]) != fmt(vals[1]) else ""
    print(f"{name:12s} " + " ".join(f"{fmt(v):>20s}" for v in vals) + mark)
