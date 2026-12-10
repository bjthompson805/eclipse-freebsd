#!/usr/bin/env python3
# Does a TLB invalidation broadcast by the boot CPU take effect on the
# secondaries? (Native 10-CPU FreeBSD: PID 1 on an E core ran the wrong code,
# as if it still translated through a stale TLB entry.)
#
# Secondaries (an E core and a P core) turn on FreeBSD's EL2 MMU setup over
# shared 4K tables mapping the test's own buffers plus TEST_VA -> page A, and
# loop reading TEST_VA. The boot CPU rewrites TEST_VA's PTE to page B and
# broadcasts TLBI (default: vaae1is, as pmap does for kernel mappings), then
# reads what each secondary now sees.
# Usage: smp_tlbi_test.py [TLBI]   TLBI = vaae1is (default) | vae1is | vmalle1is
import os, sys, time, struct
from m1n1.setup import *
from m1n1.asm import ARMAsm

TLBI = sys.argv[1] if len(sys.argv) > 1 else "vaae1is"
CPUS = [int(c) for c in os.environ.get("CPUS", "1,7").split(",")]
WDT_COUNT, WDT_ALARM, WDT_CTL = 0x10, 0x14, 0x1c
wdt = u.adt["/arm-io/wdt"].get_reg(0)[0]
alarm = 150 * 24_000_000
assert alarm < 1 << 32
p.write32(wdt + WDT_ALARM, alarm); p.write32(wdt + WDT_COUNT, 0); p.write32(wdt + WDT_CTL, 4)

MAIR, SCTLR, TCR = 0x4bbff4400, 0x200001834f5d93d, 0xb5103510
mmfr0 = u.mrs("s3_0_c0_c7_0")
TCR |= (mmfr0 & 7) << 32
if (mmfr0 >> 4) & 0xf == 2:
    TCR |= 1 << 36
TCR |= 1 << 39
SENTINEL = 0xdead0000deadbeef
TEST_VA = 0x700000000000                        # TTBR0, unused by anything else
PAT_A, PAT_B = 0xaaaaaaaaaaaaaaaa, 0xbbbbbbbbbbbbbbbb

code = u.memalign(0x1000, 0x1000)
bsp_code = u.memalign(0x1000, 0x1000)
res = u.memalign(0x1000, 0x1000)
param = u.memalign(0x1000, 0x1000)
page_a = u.memalign(0x1000, 0x1000)
page_b = u.memalign(0x1000, 0x1000)
POOL = 0x100000                                 # room for 256 tables
pool = u.memalign(0x1000, POOL)
iface.writemem(page_a, struct.pack("<Q", PAT_A) * 512)
iface.writemem(page_b, struct.pack("<Q", PAT_B) * 512)

# 4K tables: identity map of the 2M window(s) holding our buffers + TEST_VA.
ATTR = (1 << 10) | (3 << 8) | (2 << 2)         # AF, inner shareable, WB
tables = {}

def tbl(key):
    return tables.setdefault(key, [0] * 512)

def idx(va, lvl):
    return (va >> (39 - 9 * lvl)) & 0x1ff

# ASID=n: like a FreeBSD user mapping: the test page is non-global (nG, bit 11),
# TTBR0 carries ASID n (bits 63:48, TCR.AS=1), and the boot CPU invalidates
# with the ASID in the TLBI operand (pmap's user-page invalidation).
ASID = int(os.environ.get("ASID", "0"), 0)
NG = (1 << 11) if ASID else 0

def map_page(va, pa, extra=0):
    k1 = ("L1", idx(va, 0)); tbl(("L0",))[idx(va, 0)] = ("T", k1)
    k2 = k1 + (idx(va, 1),); tbl(k1)[idx(va, 1)] = ("T", k2)
    k3 = k2 + (idx(va, 2),); tbl(k2)[idx(va, 2)] = ("T", k3)
    tbl(k3)[idx(va, 3)] = pa | ATTR | extra | 3
    return k3, idx(va, 3)

used = [code, bsp_code, res, param, page_a, page_b, pool, pool + POOL - 1]
lo, hi = min(used) & ~0xfff, (max(used) + 0x1000) & ~0xfff
for a in range(lo, hi, 0x1000):
    map_page(a, a)
test_tbl, test_idx = map_page(TEST_VA, page_a, NG)
keys = list(tables)
assert len(keys) <= POOL // 0x1000, len(keys)
addr = {k: pool + 0x1000 * i for i, k in enumerate(keys)}
blob = b"".join(struct.pack("<512Q", *[(addr[v[1]] | 3) if isinstance(v, tuple) else v
                                       for v in tables[k]]) for k in keys)
iface.writemem(pool, blob)
p.dc_cvac(pool, len(blob))
ttbr = addr[("L0",)] | (ASID << 48)
pte_addr = addr[test_tbl] + 8 * test_idx
print(f"{len(keys)} tables, TEST_VA {TEST_VA:#x} -> A {page_a:#x}, PTE at {pte_addr:#x}")

iface.writemem(param, struct.pack("<5Q", ttbr, TCR, MAIR, SCTLR, TEST_VA))
SEC = """
mov x9, #1
str x9, [x0]
dsb sy
ldp x2, x3, [x1]
ldp x4, x5, [x1, #16]
ldr x6, [x1, #32]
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
mov x9, #2
str x9, [x0]
mov x7, #0
1:
ldr x8, [x6]
str x8, [x0, #8]
add x7, x7, #1
str x7, [x0, #16]
b 1b
"""
c = ARMAsm(SEC, code)
iface.writemem(code, c.data)
p.dc_cvau(code, len(c.data)); p.ic_ivau(code, len(c.data))

# Boot CPU: write the new PTE, then broadcast the invalidation like pmap.
op = {"vaae1is": "tlbi vaae1is, x3", "vae1is": "tlbi vae1is, x3",
      "vmalle1is": "tlbi vmalle1is", "vale1is": "tlbi vale1is, x3",
      "aside1is": "tlbi aside1is, x3"}[TLBI]
BSP = f"""
str x1, [x0]
dsb ishst
lsr x3, x2, #12
orr x3, x3, x4
{op}
dsb ish
isb
ret
"""
bc = ARMAsm(BSP, bsp_code)
iface.writemem(bsp_code, bc.data)
p.dc_cvau(bsp_code, len(bc.data)); p.ic_ivau(bsp_code, len(bc.data))

p.smp_start_secondaries()
for cpu in CPUS:
    p.write64(res + 0x40 * cpu, SENTINEL)
    p.smp_call(cpu, code, res + 0x40 * cpu, param)
time.sleep(0.5)

def show(tag):
    out = []
    for cpu in CPUS:
        s = res + 0x40 * cpu
        st, val, n = p.read64(s), p.read64(s + 8), p.read64(s + 16)
        who = "A" if val == PAT_A else "B" if val == PAT_B else f"{val:#x}"
        out.append(f"cpu{cpu}: state {st if st < 16 else '?'} sees {who} (loops {n})")
    print(f"{tag}: " + "; ".join(out))

show("before remap")
ISSUER = os.environ.get("ISSUER")
if ISSUER:
    # The invalidation comes from another secondary set up exactly like the
    # readers (FreeBSD's MMU state), as in a native boot, instead of from
    # m1n1's boot CPU. The boot CPU only rewrites the PTE.
    icpu = int(ISSUER)
    operand = (TEST_VA >> 12) | (ASID << 48)
    if TLBI == "aside1is":
        operand = ASID << 48                    # by ASID only: VA bits RES0
    iface.writemem(param + 0x40, struct.pack("<Q", operand))
    p.write64(pte_addr, page_b | ATTR | NG | 3)
    p.dc_cvac(pte_addr, 8)
    tl = {"vaae1is": "tlbi vaae1is, x3", "vae1is": "tlbi vae1is, x3",
          "vmalle1is": "tlbi vmalle1is", "vale1is": "tlbi vale1is, x3",
          "aside1is": "tlbi aside1is, x3"}[TLBI]
    ISSUE = SEC.split("mov x7, #0")[0].replace("mov x9, #2\nstr x9, [x0]\n", "") + f"""
ldr x3, [x1, #0x40]
dsb ishst
{tl}
dsb ish
isb
mov x9, #3
str x9, [x0]
dsb sy
1:
b 1b
"""
    ic = ARMAsm(ISSUE, bsp_code)
    iface.writemem(bsp_code, ic.data)
    p.dc_cvau(bsp_code, len(ic.data)); p.ic_ivau(bsp_code, len(ic.data))
    p.write64(res + 0x40 * icpu, SENTINEL)
    p.smp_call(icpu, bsp_code, res + 0x40 * icpu, param)
    time.sleep(0.2)
    print(f"remapped; {TLBI} issued by cpu{icpu} with FreeBSD MMU state "
          f"(state {p.read64(res + 0x40 * icpu):#x}, 3 = done)")
else:
    p.call(bsp_code, pte_addr, page_b | ATTR | NG | 3, TEST_VA, ASID << 48)
    print(f"remapped (ASID {ASID:#x}, nG {bool(NG)})")
time.sleep(0.2)
show(f"after remap + {TLBI} from boot CPU")
time.sleep(1)
show("1 s later")

# Reset out of this state and keep the stub's proxy window for the next test.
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
