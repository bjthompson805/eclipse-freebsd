#!/usr/bin/env python3
# Bare metal: boot the MTP ASC (firmware pre-loaded by iBoot), run the MTP DockChannel protocol,
# log init messages / HID descriptors / reports. No SMC (GPIO requests only logged), no DAPF.
# Adapted from m1n1 proxyclient experiments/mtp.py.
import struct, time, traceback
from m1n1.setup import *
from m1n1.fw.asc import StandardASC
from m1n1.hw.dart import DART
from m1n1.hw.dockchannel import DockChannel
from m1n1.fw import mtp as M

class TPAccel(M.MTPHIDInterface):
    NAME = "tp-accel"
M.MTPProtocol.INTERFACES.append(TPAccel)
_orig_gi = M.MTPProtocol.get_interface
def get_interface(self, iface, name):
    if name == "mtp":   # would clobber MTPProtocol.mtp (the ASC) via setattr
        name = "mtp-dev"
    if iface not in self.iface and not any(c.NAME == name for c in self.INTERFACES):
        cls = type("Generic_" + name, (M.MTPHIDInterface,), {"NAME": name})
        self.INTERFACES.append(cls)
    return _orig_gi(self, iface, name)
M.MTPProtocol.get_interface = get_interface

class NoSMC:
    pass

def gpio_report(self, msg):
    m = M.NotificationMsg.parse(msg)
    if isinstance(m, M.GPIORequestMsg):
        self.log(f"GPIO request (not serviced, acking): {m}")
        ack = M.GPIOAckMsg(); ack.unk = 0; ack.msg = m
        self.device_control(ack)
        return
    orig_report(self, msg)
orig_report = M.MTPCommInterface.report
M.MTPCommInterface.report = gpio_report

orig_hid_packet = M.MTPInterface.packet
def hid_packet(self, pkt):
    if self.NAME != "comm":
        print(f"[PKT] {self.NAME}/{self.iface}: {pkt.hex()}", flush=True)
    return orig_hid_packet(self, pkt)
M.MTPHIDInterface.packet = hid_packet

DB = 0x394800000
def dartdiag(tag):
    print(f"[{tag}] DART tcr " + " ".join(f"{p.read32(DB + 0x1000 + 4 * s):x}" for s in range(4)) +
          " ttbr " + " ".join(f"{p.read32(DB + 0x1400 + 4 * s):x}" for s in range(4)) +
          f" err {p.read32(DB + 0x100):#x} addr {p.read32(DB + 0x174):#x}:{p.read32(DB + 0x170):#x}", flush=True)
dartdiag("start")

# DAPF (dart-mtp reg[1]): show iBoot's state, then program the ADT allow-list (m1n1 dapf_init_t8110a)
DAPF = 0x394810000
def dapfdiag(tag):
    for i in range(10):
        b = DAPF + 0x40 * i
        print(f"[{tag}] dapf[{i}] r0 {p.read32(b):#x} r4 {p.read32(b + 4):#x} "
              f"start {p.read64(b + 8):#x} end {p.read64(b + 0x10):#x} r20 {p.read32(b + 0x20):#x}", flush=True)
import construct
cfg = u.adt["/arm-io/dart-mtp"].dapf_instance_0
for i, c in enumerate(cfg):
    b = DAPF + 0x40 * i
    p.write32(b + 4, c.r4); p.write64(b + 8, c.start); p.write64(b + 0x10, c.end)
    p.write32(b, (c.r0h << 4) | c.r0l); p.write32(b + 0x20, c.r20)
dapfdiag("set")
dart = DART.from_adt(u, "/arm-io/dart-mtp", iova_range=(0x2000000, 0x12000000))
dart.dart.regs.TCR[0].set(BYPASS_DAPF=0, BYPASS_DART=0, TRANSLATE_ENABLE=1)
dartdiag("after from_adt")

dcnode = u.adt["/arm-io/dockchannel-mtp"]
dc = DockChannel(u, dcnode.get_reg(1)[0], dcnode.get_reg(2)[0], 1)
print(f"DC rx_count {dc.rx_count}", flush=True)
while dc.rx_count:
    print("drain", dc.read(dc.rx_count).hex(), flush=True)

mtp = StandardASC(u, u.adt["/arm-io/mtp"].get_reg(0)[0], dart, stream=0)
mtp.verbose = 1
mtp.allow_phys = True
def diag(tag):
    a = mtp.asc
    print(f"[{tag}] cpu_ctrl {a.CPU_CONTROL.val:#x} cpu_status {a.CPU_STATUS.val:#x} "
          f"inbox_ctrl {a.INBOX_CTRL.val:#x} outbox_ctrl {a.OUTBOX_CTRL.val:#x} "
          f"reg1 {p.read32(0x394050000):#x}", flush=True)
    dartdiag(tag)
diag("pre")
print("booting MTP ASC", flush=True)
import re
SRAM = 0x394c00000
sram0 = iface.readmem(SRAM, 0x100000)
from m1n1.fw.asc.mgmt import Mgmt_SetAPPower, Mgmt_SetIOPPower
try:
    mtp.boot()
except Exception as e:
    print("boot:", e, flush=True)
    diag("after RUN")
    print("sending SetIOPPower 0x220 + SetAPPower 0x20", flush=True)
    mtp.mgmt.send(Mgmt_SetIOPPower(STATE=0x220))
    mtp.mgmt.send(Mgmt_SetAPPower(STATE=0x20))
    try:
        mtp.mgmt.wait_boot(5)
    except Exception as e:
        print("wait_boot:", e, flush=True)
    diag("after power msgs")
    sram1 = iface.readmem(SRAM, 0x100000)
    old = set(re.findall(rb"[\x20-\x7e]{8,}", sram0))
    for m in re.finditer(rb"[\x20-\x7e]{8,}", sram1):
        if m.group() not in old:
            print(f"new str @{SRAM + m.start():#x}: {m.group().decode()}", flush=True)
    print(f"iop {mtp.mgmt.iop_power_state:#x} ap {mtp.mgmt.ap_power_state:#x}", flush=True)
print("MTP booted", flush=True)

mp = M.MTPProtocol(u, dcnode["mtp-transport"], mtp, dc, NoSMC())
try:
    t0 = time.time()
    while time.time() - t0 < 90:
        mtp.work_pending()
        while dc.rx_count:
            mp.work()
        time.sleep(0.01)
    print("ifaces:", {k: (v.NAME, v.initialized) for k, v in mp.iface.items()}, flush=True)
except Exception:
    traceback.print_exc()
print("DONE", flush=True)
