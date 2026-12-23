#!/usr/bin/env python3
# Does DC ZVA zero exactly the 64 bytes DCZID_EL0 reports, on every core?
# (libc's memset uses DC ZVA in 64-byte steps when DCZID says 64; a core that
# zeroes more would silently clobber the bytes after a memset'd buffer.)
# A 4K buffer is filled with 0xff; one DC ZVA at +0x800 (aligned to 1K) runs on
# the boot CPU and on secondaries with FreeBSD's MMU setup (DC ZVA needs Normal
# memory); then the zeroed span is measured.
# Usage: smp_zva_test.py
import os, sys, time, struct
from m1n1.setup import *
from m1n1.asm import ARMAsm

CPUS = [int(c) for c in os.environ.get("CPUS", "1,7").split(",")]
WDT_COUNT, WDT_ALARM, WDT_CTL = 0x10, 0x14, 0x1c
wdt = u.adt["/arm-io/wdt"].get_reg(0)[0]
p.write32(wdt + WDT_ALARM, 120 * 24_000_000); p.write32(wdt + WDT_COUNT, 0); p.write32(wdt + WDT_CTL, 4)

MAIR, SCTLR, TCR = 0x4bbff4400, 0x200001834f5d93d, 0xb5103510
mmfr0 = u.mrs("s3_0_c0_c7_0")
TCR |= (mmfr0 & 7) << 32
if (mmfr0 >> 4) & 0xf == 2:
    TCR |= 1 << 36
TCR |= 1 << 39
SENTINEL = 0xdead0000deadbeef

code = u.memalign(0x1000, 0x1000)
bsp_code = u.memalign(0x1000, 0x1000)
res = u.memalign(0x1000, 0x1000)
param = u.memalign(0x1000, 0x1000)
bufs = {c: u.memalign(0x1000, 0x1000) for c in [-1] + CPUS}
POOL = 0x100000
pool = u.memalign(0x1000, POOL)

ATTR = (1 << 10) | (3 << 8) | (2 << 2)
tables = {}
def tbl(key):
    return tables.setdefault(key, [0] * 512)
def idx(va, lvl):
    return (va >> (39 - 9 * lvl)) & 0x1ff
def map_page(va, pa):
    k1 = ("L1", idx(va, 0)); tbl(("L0",))[idx(va, 0)] = ("T", k1)
    k2 = k1 + (idx(va, 1),); tbl(k1)[idx(va, 1)] = ("T", k2)
    k3 = k2 + (idx(va, 2),); tbl(k2)[idx(va, 2)] = ("T", k3)
    tbl(k3)[idx(va, 3)] = pa | ATTR | 3
used = [code, bsp_code, res, param, pool, pool + POOL - 1] + list(bufs.values())
lo, hi = min(used) & ~0xfff, (max(used) + 0x1000) & ~0xfff
for a in range(lo, hi, 0x1000):
    map_page(a, a)
keys = list(tables)
assert len(keys) <= POOL // 0x1000, len(keys)
addr = {k: pool + 0x1000 * i for i, k in enumerate(keys)}
blob = b"".join(struct.pack("<512Q", *[(addr[v[1]] | 3) if isinstance(v, tuple) else v
                                       for v in tables[k]]) for k in keys)
iface.writemem(pool, blob)
p.dc_cvac(pool, len(blob))
ttbr = addr[("L0",)]

for b in bufs.values():
    iface.writemem(b, b"\xff" * 0x1000)
    p.dc_civac(b, 0x1000)

# Secondary: FreeBSD MMU on, then one DC ZVA at buf+0x800, dsb, mark, park.
iface.writemem(param, struct.pack("<4Q", ttbr, TCR, MAIR, SCTLR))
SEC = """
dsb sy
ldp x2, x3, [x1]
ldp x4, x5, [x1, #16]
msr daifset, #0xf
msr mair_el1, x4
msr tcr_el1, x3
msr ttbr0_el1, x2
msr ttbr1_el1, x2
isb
tlbi vmalle1
dsb sy
isb
ic iallu
dsb sy
isb
msr sctlr_el1, x5
isb
mrs x9, s3_3_c0_c0_7
str x9, [x0, #8]
add x10, x6, #0x800
dc zva, x10
dsb sy
dc civac, x10
dsb sy
mov x9, #2
str x9, [x0]
dsb sy
1:
b 1b
"""
c = ARMAsm(SEC.replace("ldp x4, x5, [x1, #16]\n", "ldp x4, x5, [x1, #16]\nldr x6, [x0, #16]\n"), code)
iface.writemem(code, c.data)
p.dc_cvau(code, len(c.data)); p.ic_ivau(code, len(c.data))

# Boot CPU (m1n1's MMU on, Normal memory): the same single DC ZVA.
bc = ARMAsm("add x1, x0, #0x800\ndc zva, x1\ndsb sy\ndc civac, x1\ndsb sy\nret\n", bsp_code)
iface.writemem(bsp_code, bc.data)
p.dc_cvau(bsp_code, len(bc.data)); p.ic_ivau(bsp_code, len(bc.data))

def span(b):
    data = iface.readmem(b, 0x1000)
    z = [i for i, x in enumerate(data) if x == 0]
    return (f"zeroed {len(z)} bytes, +{z[0]:#x}..+{z[-1]:#x}" if z else "zeroed nothing")

p.call(bsp_code, bufs[-1])
print(f"boot CPU: DCZID {u.mrs('s3_3_c0_c0_7'):#x}; {span(bufs[-1])}")

p.smp_start_secondaries()
for cpu in CPUS:
    s = res + 0x40 * cpu
    p.write64(s, SENTINEL); p.write64(s + 16, bufs[cpu])
    p.smp_call(cpu, code, s, param)
    t0 = time.time()
    while p.read64(s) != 2 and time.time() - t0 < 2:
        time.sleep(0.01)
    st = p.read64(s)
    p.dc_civac(bufs[cpu], 0x1000)
    print(f"cpu{cpu}: state {st if st < 16 else '?'} DCZID {p.read64(s + 8):#x}; {span(bufs[cpu])}")

p.write32(wdt + WDT_ALARM, 24_000_000); p.write32(wdt + WDT_COUNT, 0)
try:
    iface.dev.close()
except Exception:
    pass
dev = os.environ.get("M1N1DEVICE", "/dev/cuaU0")
t0 = time.time()
while os.path.exists(dev) and time.time() - t0 < 30:
    time.sleep(0.1)
while not os.path.exists(dev) and time.time() - t0 < 120:
    time.sleep(0.1)
import subprocess
r = subprocess.run([sys.executable, "-c", "from m1n1.setup import *; print('held')"],
                   capture_output=True, text=True, timeout=60)
print("HOLD: Mac kept in the stub proxy" if "held" in r.stdout else "HOLD: failed")
