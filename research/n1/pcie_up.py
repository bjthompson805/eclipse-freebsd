#!/usr/bin/env python3
# T8142 (J815) internal PCIe port 0 bring-up from the state iBoot leaves (port in reset, PERST# asserted,
# RC handshake already done). Port/lane/pad sequence: hardware facts from aurora's J813 port cycle.
import time
from m1n1.setup import *
ECAM, PORT, PHY, PAD = 0x1cb0000000, 0x488028000, 0x48f010000, 0x39a000300
TUNE_130 = 0x03020000

def upd(a, clear, set_):
    p.write32(a, (p.read32(a) & ~clear) | set_)

def wait(a, mask, want, us, what):
    t = time.time() + us / 1e6 + 0.05
    while time.time() < t:
        v = p.read32(a)
        if v & mask == want:
            return True
    print(f"timeout: {what} ({a:#x} = {v:#010x})", flush=True)
    return False

def cfg(off):
    return p.read32(ECAM + off)

def dump(tag):
    print(f"{tag}: 800 {p.read32(PORT+0x800):#x} 804 {p.read32(PORT+0x804):#x} 82c {p.read32(PORT+0x82c):#x} "
          f"a8 {p.read32(PORT+0xa8):#x} 208 {p.read32(PORT+0x208):#x} phy {p.read32(PHY):#x} pad {p.read32(PAD):#x}",
          flush=True)

# N1 power (reg_on): pci-bridge0 function-reset = pKW4('gP13', 0x800000), level in the low 16 bits.
from m1n1.fw.smc import SMCClient
smc = SMCClient(u, u.adt["arm-io/smc"].get_reg(0)[0], None)
smc.start()
smc.start_ep(0x20)
smc.epmap[0x20].write32("gP13", 0x00800001)
time.sleep(0.05)

# Controller + shared PHY (T8122-style flow; T8142 windows: rc reg[1], phy tunables reg[2],
# phy ctrl reg[3], phy-ip reg[4], axi2af reg[5], phy common reg[2]+0x4000).
APCIE, RC, PHYCTL, PHYCMN, PHYIP = "/arm-io/apcie", 0x48c000000, 0x48f020000, 0x48f004000, 0x48f040000
def chk(r, what):
    print(f"{what}: {r}", flush=True)
    if r: raise SystemExit(1)
chk(p.pmgr_adt_power_enable(APCIE), "power")
chk(p.tunables_apply_local(APCIE, "apcie-axi2af-tunables", 5), "axi2af tunables")
p.write32(RC + 4, 0)
chk(p.tunables_apply_local(APCIE, "apcie-phy-tunables", 2), "phy tunables")
print(f"phyctl {p.read32(PHYCTL):#x} +4 {p.read32(PHYCTL+4):#x} +8 {p.read32(PHYCTL+8):#x} cmn {p.read32(PHYCMN):#x}", flush=True)
upd(PHYCTL, 0, 1)
if not wait(PHYCTL, 4, 4, 50000, "PHY CLK0 ack"): raise SystemExit(1)
upd(PHYCTL, 0, 2)
if not wait(PHYCTL, 8, 8, 50000, "PHY CLK1 ack"): raise SystemExit(1)
upd(PHYCTL, 0x10, 0)
upd(PHYCTL + 4, 0, 1)
chk(p.tunables_apply_local_addr(APCIE, "apcie-phy-ip-pll-tunables", PHYIP), "pll tunables")
chk(p.tunables_apply_local_addr(APCIE, "apcie-phy-ip-auspma-tunables", PHYIP), "auspma tunables")
upd(PHYCTL + 4, 0, 0x10)
upd(PHYCMN, 3, 1)
ok = wait(PHYCTL + 8, 1, 1, 250000, "PHY clock enable")
print(f"phyctl {p.read32(PHYCTL):#x} +4 {p.read32(PHYCTL+4):#x} +8 {p.read32(PHYCTL+8):#x} cmn {p.read32(PHYCMN):#x}", flush=True)
if not ok: raise SystemExit(1)
upd(PHYCTL, 0, 0x200)
p.write32(RC + 0x54, 0x140)
p.write32(RC + 0x50, 1)
if not wait(RC + 0x58, 1, 1, 250000, "RC init"): raise SystemExit(1)
dump("start")
gpio = p.read32(PAD)
reset = [(0x88, 0x110), (0x100, 0xffffffff), (0x148, 0xffffffff), (0x210, 0xffffffff), (0x80, 0), (0x84, 0),
         (0x104, 0xfffffff0), (0x124, 0x100), (0x16c, 0), (0x13c, 0), (0x800, 0x00100100), (0x808, 0x001001ff),
         (0x82c, 0x00010000)]
for o, v in reset:
    p.write32(PORT + o, v)
for i in range(16):
    p.write32(PORT + 0x3000 + 4 * i, 0)
for i in range(256):
    p.write32(PORT + 0x3800 + 4 * i, 0)
for o, v in ((0x130, TUNE_130), (0x140, 0x10), (0x144, 0x00253770), (0x21c, 0), (0x834, 0), (0x83c, 0)):
    p.write32(PORT + o, v)
upd(PORT + 0x800, 0, 1)
time.sleep(0.001)
upd(PHY, 0, 1)
ok = wait(PHY, 4, 4, 50000, "phy clk0 ack")
upd(PHY, 0, 2)
ok = wait(PHY, 8, 8, 50000, "phy clk1 ack") and ok
upd(PHY, 0x10, 0)
time.sleep(0.001)
upd(PHY, 0, 0x200)
upd(PHY, 0, 0x400)
time.sleep(0.001)
dump("phy up")
upd(PORT + 0x82c, 0, 1)
p.write32(PAD, (gpio & ~0xf) | 3)          # release PERST#
time.sleep(0.1)                            # perst-to-config 100 ms
p.read32(PHY)
wait(PORT + 0xa8, 3, 0, 20000, "pipe idle")
upd(PORT + 0x82c, 1 << 16, 0)
if not wait(PORT + 0x804, 1, 1, 200000, "port run"):
    dump("fail"); raise SystemExit(1)
upd(PORT + 0x800, 0x100, 0)
dump("port run")
print(f"root 00:00.0 id {cfg(0):#010x} class {cfg(8):#010x} ltssm {cfg(0x728):#x}", flush=True)
v = cfg(0x8bc); p.write32(ECAM + 0x8bc, v ^ 1)
v = cfg(0x80); p.write32(ECAM + 0x80, v | 0x400)
upd(PHY, 0, 1 << 31)
upd(PORT + 0x80, 0, 1)                     # LTSSM enable
for i in range(2000):
    l = cfg(0x728) & 0x3f
    if l == 0x11:
        break
    time.sleep(0.001)
print(f"LTSSM {l:#x} after {i} ms", flush=True)
dump("end")
time.sleep(0.1)
# Root port: secondary bus 1 so the endpoint shows up behind it.
p.write32(ECAM + 0x18, 0x00010100)
EP = ECAM + (1 << 20)
for f in range(3):
    print(f"01:00.{f}: id {p.read32(EP + (f << 12)):#010x} class {p.read32(EP + (f << 12) + 8):#010x}", flush=True)
