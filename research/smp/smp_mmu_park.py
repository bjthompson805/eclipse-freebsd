#!/usr/bin/env python3
# Native FreeBSD resets the M5 ~10-15 s after it takes over the secondaries,
# while they wait in its pen; m1n1-parked secondaries (MMU off) survive. Here
# every secondary turns its EL2 MMU on the way FreeBSD's start_mmu does (its
# MAIR, TCR, SCTLR_MMU_ON; 4K granule) over a direct map of all OS RAM built
# like pmap_bootstrap_dmap (1G/2M blocks only inside a range, 4K at the edges,
# CTRR C/D left out), then waits in a WFE loop polling a shared word like the
# FreeBSD pen. Survive HOLD seconds or not.
# Usage: smp_mmu_park.py [HOLD] [MODE]
#   MODE freebsd (default): FreeBSD's MMU setup as above
#        m1n1: control, m1n1's own MMU setup (p.mmu_init_secondary: 16K granule,
#              m1n1's tables and SCTLR), then the same WFE pen
import os, sys, time, struct
from m1n1.setup import *
from m1n1.asm import ARMAsm

def hold_window(dev):
    """After the Mac resets, connect to the stub's 5 s proxy window at once so
    m1n1 stays in its proxy and FreeBSD never boots: the next test can start
    straight away, with no SSH reboot."""
    import subprocess
    if not os.path.exists(dev):
        print("HOLD: no proxy device; the Mac will boot FreeBSD")
        return
    r = subprocess.run([sys.executable, "-c", "from m1n1.setup import *; print('held')"],
                       capture_output=True, text=True, timeout=60)
    print("HOLD: Mac kept in the stub proxy" if "held" in r.stdout else
          f"HOLD: failed ({r.stdout[-200:]} {r.stderr[-200:]})")

HOLD = int(sys.argv[1]) if len(sys.argv) > 1 else 60
MODE = sys.argv[2] if len(sys.argv) > 2 else "freebsd"
WDT_COUNT, WDT_ALARM, WDT_CTL = 0x10, 0x14, 0x1c
SENTINEL = 0xdead0000deadbeef
wdt = u.adt["/arm-io/wdt"].get_reg(0)[0]
# The alarm is a 32-bit count of 24 MHz ticks (max ~178 s). (HOLD + 120) s
# overflowed it to ~1 s and every run "reset" at 1.0 s from this watchdog.
alarm = (HOLD + 60) * 24_000_000
assert alarm < 1 << 32, f"WDT alarm {alarm} overflows 32 bits"
p.write32(wdt + WDT_ALARM, alarm)
p.write32(wdt + WDT_COUNT, 0); p.write32(wdt + WDT_CTL, 4)

# FreeBSD values (armreg.h, computed by the host compiler)
MAIR = 0x4bbff4400
SCTLR = 0x200001834f5d93d
TCR = 0xb5103510
mmfr0 = u.mrs("s3_0_c0_c7_0")                   # ID_AA64MMFR0_EL1
TCR |= (mmfr0 & 7) << 32                       # IPS
if (mmfr0 >> 4) & 0xf == 2:
    TCR |= 1 << 36                             # AS (16-bit ASID)
TCR |= 1 << 39                                 # HA (FreeBSD sets it when HAFDBS >= AF)

def region(node, name):
    v = u.adt[node]._properties[name]
    if isinstance(v, bytes):
        return int.from_bytes(v[:8], "little"), int.from_bytes(v[8:16], "little")
    return v[0], v[1]

ram_base, ram_size = region("/chosen/carveout-memory-map", "region-id-24")

code = u.malloc(0x1000)
res = u.malloc(0x1000)
param = u.malloc(0x100)
# MAPMIN=1: map only the 2M window(s) around the buffers this test uses
# (allocated up front) instead of all of OS RAM.
MAPMIN = bool(os.environ.get("MAPMIN"))
if MAPMIN:
    pre_vec = u.memalign(0x800, 0x1000)
    pre_rec = u.malloc(0x100)
    pre_pool = u.memalign(0x1000, 0x20000)

def on_cpu(cpu, src, timeout=2.0):
    c = ARMAsm(src + "\nmov x9, #1\nstr x9, [x0]\nret\n", code)
    iface.writemem(code, c.data)
    p.dc_cvau(code, len(c.data)); p.ic_ivau(code, len(c.data))
    p.write64(res, SENTINEL)
    p.smp_call(cpu, code, res)
    t0 = time.time()
    while p.read64(res) == SENTINEL and time.time() - t0 < timeout:
        time.sleep(0.01)
    return None if p.read64(res) == SENTINEL else p.read64(res + 8)

p.smp_start_secondaries()
cpus = [i for i in range(10) if p.smp_is_alive(i)]
if os.environ.get("CPUS"):                     # e.g. CPUS=1 or CPUS=1,2
    cpus = [int(c) for c in os.environ["CPUS"].split(",")]
# CTRR C/D bounds as the secondaries see them (EL1 encodings, VHE-redirected).
ctrr = []
if os.environ.get("NOCTRR"):
    # Don't touch the secondary's CTRR registers at all (suspected trigger);
    # MAPMIN maps only m1n1 heap, which is never inside CTRR.
    ctrr = [(0, 0), (0, 0)]
else:
    for lo, hi in (("s3_0_c11_c0_0", "s3_0_c11_c0_1"), ("s3_0_c11_c0_2", "s3_0_c11_c0_3")):
        a = on_cpu(cpus[0], f"mrs x1, {lo}\nstr x1, [x0, #8]")
        b = on_cpu(cpus[0], f"mrs x1, {hi}\nstr x1, [x0, #8]")
        ctrr.append((a, b))
print(f"OS RAM {ram_base:#x}+{ram_size:#x}; CTRR C/D {[(hex(a), hex(b)) for a, b in ctrr]}")

# Usable ranges: OS RAM minus the CTRR ranges (page-rounded, UPR inclusive)
# and minus every iBoot /chosen/memory-map region (SEPFW, TrustCache, ...),
# which FreeBSD gets as EFI Reserved and never maps.
holes = [(a, b) for a, b in ctrr]
for name, v in u.adt["/chosen/memory-map"]._properties.items():
    if isinstance(v, bytes) and len(v) == 16:
        a, s = int.from_bytes(v[:8], "little"), int.from_bytes(v[8:], "little")
    elif isinstance(v, (list, tuple)) and len(v) == 2:
        a, s = v
    else:
        continue
    if a and s:
            print(f"memory-map hole {name}: {a:#x}+{s:#x}")
            holes.append((a, a + s - 1))
ranges = [(ram_base, ram_base + ram_size)]
for a, b in holes:
    lo, hi = a & ~0xfff, (b | 0xfff) + 1
    out = []
    for s, e in ranges:
        if hi <= s or lo >= e:
            out.append((s, e))
            continue
        if s < lo: out.append((s, lo))
        if hi < e: out.append((hi, e))
    ranges = out
if MAPMIN:
    M2_ = 1 << 21
    used = [code, res, param, pre_vec, pre_rec, pre_pool, pre_pool + 0x1ffff]
    lo, hi = min(used) & ~(M2_ - 1), (max(used) + M2_) & ~(M2_ - 1)
    for a, b in holes:
        assert b < lo or a >= hi, f"hole {a:#x}-{b:#x} inside the minimal window"
    ranges = [(lo, hi)]
print("mapped ranges: " + ", ".join(f"{s:#x}-{e:#x}" for s, e in ranges))

# Build 4K-granule tables (L0..L3) in Python, then place them.
ATTR = (1 << 10) | (3 << 8) | (2 << 2)         # AF, inner shareable, AttrIdx 2 (WB)
# xn / el1xn: like FreeBSD's DMAP, everything execute-never (PXN 53, UXN 54)
# except the one page holding our code, so the secondary has no executable
# mappings to fetch from speculatively.
XN_MODE = MODE in ("xn", "el1xn")
XN = (1 << 53) | (1 << 54)
CODE_PAGE = code & ~0xfff
tables = {}                                    # key -> list of 512 entries

def leaf_attr(pa, size):
    if XN_MODE and not (size == 0x1000 and pa == CODE_PAGE):
        return ATTR | XN
    return ATTR

def tbl(key):
    if key not in tables:
        tables[key] = [0] * 512
    return tables[key]

def idx(va, lvl):
    return (va >> (39 - 9 * lvl)) & 0x1ff

def mapping(pa, size, lvl):
    # returns path keys; children referenced by key, resolved later
    l0 = tbl(("L0",))
    k1 = ("L1", idx(pa, 0))
    l0[idx(pa, 0)] = ("T", k1)
    l1 = tbl(k1)
    if lvl == 1:
        l1[idx(pa, 1)] = pa | leaf_attr(pa, size) | 1
        return
    k2 = k1 + (idx(pa, 1),)
    l1[idx(pa, 1)] = ("T", k2)
    l2 = tbl(k2)
    if lvl == 2:
        l2[idx(pa, 2)] = pa | leaf_attr(pa, size) | 1
        return
    k3 = k2 + (idx(pa, 2),)
    l2[idx(pa, 2)] = ("T", k3)
    tbl(k3)[idx(pa, 3)] = pa | leaf_attr(pa, size) | 3

G, M2, K4 = 1 << 30, 1 << 21, 1 << 12
for s, e in ranges:
    a = s
    while a < e:
        # In XN mode the code page must get its own 4K entry, so no block may cover it.
        covers = lambda size: XN_MODE and a <= CODE_PAGE < a + size
        if a % G == 0 and a + G <= e and not covers(G):
            mapping(a, G, 1); a += G
        elif a % M2 == 0 and a + M2 <= e and not covers(M2):
            mapping(a, M2, 2); a += M2
        else:
            mapping(a, K4, 3); a += K4

keys = list(tables)
if MAPMIN:
    assert len(keys) <= 32, len(keys)
    pool = pre_pool
else:
    pool = u.memalign(0x1000, 0x1000 * len(keys))
addr = {k: pool + 0x1000 * i for i, k in enumerate(keys)}
blob = b""
for k in keys:
    ent = [(addr[v[1]] | 3) if isinstance(v, tuple) else v for v in tables[k]]
    blob += struct.pack("<512Q", *ent)
iface.writemem(pool, blob)
p.dc_cvac(pool, len(blob))
ttbr = addr[("L0",)]
print(f"{len(keys)} tables at {pool:#x}, TTBR {ttbr:#x}, TCR {TCR:#x}")

flag = res + 0x800
p.write64(flag, 0)
# per-CPU result slots: res + 0x10 * cpu (1 = before MMU on, 2 = MMU on, parked)
if os.environ.get("NO_M"):
    # Same SCTLR write but MMU (M), caches (C, I) left off: is it the M bit, or
    # another bit of the FreeBSD SCTLR value?
    SCTLR &= ~((1 << 0) | (1 << 2) | (1 << 12))
    print(f"SCTLR {SCTLR:#x} (M, C, I off)")
if MODE in ("nocache", "el1nocache"):
    # Translation on, caches off (SCTLR.C bit 2, SCTLR.I bit 12 cleared): does
    # the reset need the secondary's caches, or only its MMU?
    SCTLR &= ~((1 << 2) | (1 << 12))
    print(f"SCTLR {SCTLR:#x} (C and I off)")
struct_params = struct.pack("<5Q", ttbr, TCR, MAIR, SCTLR, flag)
iface.writemem(param, struct_params)
PARK = """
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
dsb sy
1:
ldr x9, [x6]
cbnz x9, 2f
wfe
b 1b
2:
b 2b
"""
if MODE == "actlr":
    # As m1n1spin, but first give each secondary the boot CPU's ACTLR_EL2,
    # ACTLR_EL1 (via ACTLR_EL12) and HACR_EL2, as m1n1's hv_init_secondary does.
    REGS3 = [("ACTLR_EL2", "s3_4_c1_c0_1"), ("ACTLR_EL12", "s3_5_c1_c0_1"), ("HACR_EL2", "s3_4_c1_c1_7")]
    boot = {n: u.mrs(e) for n, e in REGS3}
    print("boot CPU: " + " ".join(f"{n}={v:#x}" for n, v in boot.items()))
    for cpu in cpus:
        before = {n: on_cpu(cpu, f"mrs x1, {e}\nstr x1, [x0, #8]") for n, e in REGS3}
        print(f"cpu{cpu} before: " + " ".join(f"{n}={v:#x}" if v is not None else f"{n}=?" for n, v in before.items()))
        for n, e in REGS3:
            on_cpu(cpu, f"ldr x1, ={boot[n]:#x}\nmsr {e}, x1\nisb\nstr x1, [x0, #8]")
        after = {n: on_cpu(cpu, f"mrs x1, {e}\nstr x1, [x0, #8]") for n, e in REGS3}
        print(f"cpu{cpu} after:  " + " ".join(f"{n}={v:#x}" if v is not None else f"{n}=?" for n, v in after.items()))
        p.mmu_init_secondary(cpu)
    print("m1n1 MMU on for " + ", ".join(map(str, cpus)) + "; boot ACTLR/HACR copied; bare spin")
    PARK = """
mov x9, #1
str x9, [x0]
msr daifset, #0xf
mov x9, #2
str x9, [x0]
dsb sy
1:
b 1b
"""
elif MODE == "m1n1spin_daif":
    # As m1n1spin but DAIF left as m1n1 has it (recorded at res + 0x10*cpu + 8).
    for cpu in cpus:
        p.mmu_init_secondary(cpu)
    print("m1n1 MMU on for " + ", ".join(map(str, cpus)) + "; bare spin, DAIF untouched")
    PARK = """
mrs x9, daif
str x9, [x0, #8]
mov x9, #2
str x9, [x0]
dsb sy
1:
b 1b
"""
elif MODE == "m1n1spin":
    # m1n1 MMU on, but park in a bare branch-to-self (no WFE, no loads),
    # like the MMU-off "plain" test of smp_park_test.py that survived.
    for cpu in cpus:
        p.mmu_init_secondary(cpu)
    print("m1n1 MMU on for " + ", ".join(map(str, cpus)) + "; bare spin")
    PARK = """
mov x9, #1
str x9, [x0]
msr daifset, #0xf
mov x9, #2
str x9, [x0]
dsb sy
1:
b 1b
"""
elif MODE == "m1n1":
    for cpu in cpus:
        p.mmu_init_secondary(cpu)
    print("m1n1 MMU on for " + ", ".join(map(str, cpus)))
    # Skip the MMU setup block: marker, then straight to the pen.
    PARK = """
mov x9, #1
str x9, [x0]
ldr x6, [x1, #32]
msr daifset, #0xf
mov x9, #2
str x9, [x0]
dsb sy
1:
ldr x9, [x6]
cbnz x9, 2f
wfe
b 1b
2:
b 2b
"""
if MODE in ("el2fbsd", "el2fbsdtrap"):
    # FreeBSD's enter_kernel_el (VHE path) EL2 setup first, as native FreeBSD's
    # APs have it, then the same FreeBSD MMU-on. m1n1's HCR 0x32488000038 also
    # has FMO/IMO/AMO and TEA, which FreeBSD's RW|APK|API|E2H|TGE drops.
    HCR_FBSD = (1 << 31) | (1 << 40) | (1 << 41) | (1 << 34) | (1 << 27)
    EL2_FBSD = f"""ldr x7, ={HCR_FBSD:#x}
msr hcr_el2, x7
isb
ldr x7, =0x30500800
msr s3_5_c1_c0_0, x7
msr cptr_el2, xzr
ldr x7, ={(1 << 10) | (1 << 11):#x}
msr cnthctl_el2, x7
msr s3_4_c1_c2_2, xzr
isb
msr hstr_el2, xzr
msr cntvoff_el2, xzr
msr vttbr_el2, xzr
isb
"""
    PARK = PARK.replace("dsb sy\nldp x2, x3, [x1]\n", "dsb sy\n" + EL2_FBSD + "ldp x2, x3, [x1]\n", 1)
    assert EL2_FBSD in PARK
rec = None
if MODE in ("trap", "el2fbsdtrap"):
    # m1n1 reboots the Mac on any unhandled exception, on any CPU. Give the
    # secondary its own vectors (VBAR_EL1 -> VBAR_EL2 under E2H) that record
    # which vector, ESR, ELR and FAR, then park: the boot CPU reads the record.
    rec = pre_rec if MAPMIN else u.malloc(0x100)
    iface.writemem(rec, b"\0" * 0x100)
    vec = pre_vec if MAPMIN else u.memalign(0x800, 0x1000)
    vsrc = "".join(f".balign 0x80\nmov x10, #{i}\nb common\n" for i in range(16))
    vsrc += f"""
.balign 0x80
common:
ldr x11, ={rec:#x}
mrs x12, esr_el1
mrs x13, elr_el1
mrs x14, far_el1
stp x10, x12, [x11]
stp x13, x14, [x11, #16]
mov x15, #0x5a
str x15, [x11, #32]
dsb sy
1:
b 1b
"""
    vc = ARMAsm(vsrc, vec)
    iface.writemem(vec, vc.data)
    p.dc_cvau(vec, len(vc.data)); p.ic_ivau(vec, len(vc.data))
    PARK = PARK.replace("msr daifset, #0xf\n",
                        f"msr daifset, #0xf\nldr x7, ={vec:#x}\nmsr vbar_el1, x7\nisb\n", 1)
    print(f"trap vectors at {vec:#x}, record at {rec:#x}")
# IDENT=1: after MMU-on, do what FreeBSD's identify_cpu() does on each AP
# (identcpu.c): read the ID registers, then for every cache level in CLIDR
# write CSSELR and read CCSIDR (I side if CTYPE bit 0, then D/unified).
if os.environ.get("IDENT"):
    idregs = ["s3_0_c0_c0_0", "s3_3_c0_c0_1",                      # MIDR, CTR_EL0
              "s3_0_c0_c5_0", "s3_0_c0_c5_1",                      # ID_AA64DFR0/1
              "s3_0_c0_c6_0", "s3_0_c0_c6_1", "s3_0_c0_c6_2",      # ID_AA64ISAR0/1/2
              "s3_0_c0_c7_0", "s3_0_c0_c7_1", "s3_0_c0_c7_2",      # ID_AA64MMFR0/1/2
              "s3_0_c0_c7_3", "s3_0_c0_c7_4",                      # ID_AA64MMFR3/4
              "s3_0_c0_c4_0", "s3_0_c0_c4_1", "s3_0_c0_c4_2",      # ID_AA64PFR0/1/2
              "s3_0_c0_c4_4"]                                      # ID_AA64ZFR0
    IDENT_SRC = "".join(f"mrs x12, {r}\n" for r in idregs) + """mrs x10, s3_1_c0_c0_1
mov x11, #0
5:
and x12, x10, #7
cbz x12, 7f
tbz x12, #0, 6f
lsl x13, x11, #1
orr x13, x13, #1
msr s3_2_c0_c0_0, x13
isb
mrs x14, s3_1_c0_c0_0
6:
tst x12, #6
b.eq 8f
lsl x13, x11, #1
msr s3_2_c0_c0_0, x13
isb
mrs x14, s3_1_c0_c0_0
8:
lsr x10, x10, #3
add x11, x11, #1
b 5b
7:
"""
    anchor = "mov x9, #2\nstr x9, [x0]\n"
    assert anchor in PARK
    PARK = PARK.replace(anchor, IDENT_SRC + anchor, 1)
    print("ident: identify_cpu register sequence after MMU-on")
# DROP=step,...: leave steps out of the FreeBSD MMU setup, to bisect which one
# resets the Mac (all of them reset together even with SCTLR.M off).
STEPS = {"mair": "msr mair_el1, x4\n", "tcr": "msr tcr_el1, x3\n",
         "ttbr0": "msr ttbr0_el1, x2\n", "ttbr1": "msr ttbr1_el1, x2\n",
         "tlbi": "tlbi vmalle1\n", "ic": "ic iallu\n", "sctlr": "msr sctlr_el1, x5\n"}
for step in filter(None, os.environ.get("DROP", "").split(",")):
    assert STEPS[step] in PARK, step
    PARK = PARK.replace(STEPS[step], "", 1)
    print(f"dropped step: {step}")
c = ARMAsm(PARK, code)
iface.writemem(code, c.data)
p.dc_cvau(code, len(c.data)); p.ic_ivau(code, len(c.data))
def mcc_planes():
    # m1n1 mcc.c mcc_init_t8142: plane bases are reg[1 + i] for i < amcc-count,
    # 4 planes, stride 0x40000.
    for path in ("/arm-io/mcc", "/arm-io/amcc"):
        try:
            node = u.adt[path]
            break
        except Exception:
            node = None
    n = node.amcc_count if hasattr(node, "amcc_count") else 1
    for i in range(n):
        base = node.get_reg(1 + i)[0]
        for plane in range(4):
            yield i, plane, base + plane * 0x40000

def mcc_show(tag):
    for i, plane, b in mcc_planes():
        print(f"MCC{i} plane{plane} {tag}: ENABLE(0x2800)={p.read32(b + 0x2800):#x} "
              f"STATUS(0x2804)={p.read32(b + 0x2804):#x} DISABLE(0x82c)={p.read32(b + 0x82c):#x}")

if os.environ.get("MCC_ENABLE"):
    # kboot_boot() runs mcc_enable_cache() before every native boot; the bare
    # proxy never does. Same sequence: ENABLE = ways (16), wait for STATUS to
    # report 16 data + 16 tag ways, then DISABLE(0x82c) = 0.
    mcc_show("before")
    want = (16 << 24) | (16 << 8)
    for i, plane, b in mcc_planes():
        p.write32(b + 0x2800, 16)
        t0 = time.time()
        while (p.read32(b + 0x2804) & ((0x7f << 24) | (0x7f << 8))) != want and time.time() - t0 < 1:
            time.sleep(0.01)
        p.write32(b + 0x82c, 0)
    mcc_show("after")

if os.environ.get("BSP_MMU_OFF"):
    # As in a native boot, where m1n1's MMU is shut down before the payload
    # runs: the boot CPU keeps serving the proxy with its MMU off.
    old_sctlr = p.mmu_disable()
    print(f"boot CPU MMU off (old SCTLR {old_sctlr:#x})")
for cpu in cpus:
    p.write64(res + 0x10 * cpu, SENTINEL)
    if MODE in ("el1", "el1nocache", "el1xn"):
        # Same FreeBSD MMU setup and pen, but run at EL1 (m1n1 el1_call: TGE
        # cleared, E2H kept, no stage 2), so the msrs hit the EL1&0 regime as
        # in a hypervisor guest instead of the EL2&0 regime.
        p.smp_call_el1(cpu, code, res + 0x10 * cpu, param)
    else:
        p.smp_call(cpu, code, res + 0x10 * cpu, param)
t0 = time.time()
try:
    time.sleep(float(os.environ.get("FIRST_WAIT", "1")))
    # NOREAD=1: never touch the slots the (cache-on) secondaries wrote, only
    # MMIO, to see whether the boot CPU reading their dirty lines is the trigger.
    if not os.environ.get("NOREAD"):
        state = {cpu: p.read64(res + 0x10 * cpu) for cpu in cpus}
        print("per-CPU state (2 = MMU on and parked): " + ", ".join(f"{c}:{v if v < 16 else 'none'}" for c, v in state.items()))
    if rec is not None:
        r = [p.read64(rec + 8 * i) for i in range(5)]
        print("TRAP " + ("vector %d ESR %#x ELR %#x FAR %#x" % tuple(r[:4]) if r[4] == 0x5a else "none taken"))
    if MODE == "m1n1spin_daif":
        print("DAIF: " + ", ".join(f"{c}:{p.read64(res + 0x10 * c + 8):#x}" for c in cpus))
    # STORM=tlbi|dc|both: while the secondaries wait, the boot CPU issues the
    # hardware-broadcast maintenance FreeBSD's pmap does during device attach
    # (inner-shareable TLB invalidates, DC CIVAC to the point of coherency).
    # AIC_ENABLE=1: FreeBSD's apple_aic attach sets AIC3_GLBCFG (+0x14) ENABLE
    # (bit 0) while the secondaries wait; m1n1 never touches it.
    if os.environ.get("AIC_ENABLE"):
        aic = u.adt["/arm-io/aic"].get_reg(0)[0]
        g = p.read32(aic + 0x14)
        print(f"AIC GLBCFG before: {g:#x}")
        p.write32(aic + 0x14, g | 1)
        print(f"AIC GLBCFG after:  {p.read32(aic + 0x14):#x}")
    storm = os.environ.get("STORM")
    if storm:
        body = {"tlbi": "tlbi vmalle1is\n", "dc": "dc civac, x1\n",
                "both": "tlbi vmalle1is\ndc civac, x1\n"}[storm]
        scode = u.malloc(0x1000)
        sbuf = u.malloc(0x1000)
        sc = ARMAsm(f"1:\n{body}dsb ish\nsubs x0, x0, #1\nb.ne 1b\nisb\nret\n", scode)
        iface.writemem(scode, sc.data)
        p.dc_cvau(scode, len(sc.data)); p.ic_ivau(scode, len(sc.data))
        n = 0
        print(f"storm {storm}: boot CPU broadcasting for {HOLD} s")
    while time.time() - t0 < HOLD:
        p.read32(wdt + WDT_COUNT)
        if storm:
            p.call(scode, 100000, sbuf)
            n += 100000
        else:
            time.sleep(1)
    if storm:
        print(f"storm: {n} iterations")
    print(f"RESULT mmu-park: survived {HOLD} s")
except Exception as e:
    print(f"RESULT mmu-park: proxy lost after {time.time() - t0:.1f} s ({e})")
    # Reset or hang? A reset brings the stub's proxy back in ~10-15 s; a hung
    # m1n1 only comes back when the watchdog (HOLD + 120 s) fires.
    dev = os.environ.get("M1N1DEVICE", "/dev/cuaU0")
    tl = time.time()
    # FreeBSD keeps the ucom node while it is open: close it or it never goes.
    try:
        iface.dev.close()
    except Exception:
        pass
    while os.path.exists(dev) and time.time() - tl < 300:
        time.sleep(0.1)
    gone = time.time() - tl
    while not os.path.exists(dev) and time.time() - tl < 300:
        time.sleep(0.1)
    print(f"RESULT device gone after {gone:.1f} s, back after {time.time() - tl:.1f} s")
    hold_window(dev)
    sys.exit(1)
# Survived: reset the Mac out of this state, then catch the stub's window.
p.write32(wdt + WDT_ALARM, 24_000_000); p.write32(wdt + WDT_COUNT, 0)
try:
    iface.dev.close()
except Exception:
    pass
dev = os.environ.get("M1N1DEVICE", "/dev/cuaU0")
tl = time.time()
while os.path.exists(dev) and time.time() - tl < 30:
    time.sleep(0.1)
while not os.path.exists(dev) and time.time() - tl < 120:
    time.sleep(0.1)
hold_window(dev)
