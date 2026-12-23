#!/usr/bin/env python3
# Read-only snapshot of the ANS (NVMe) coprocessor, controller, mailbox and SART state as iBoot left it.
# Addresses: J815 DT (t8142-j813-nvme.dtsi): ans 0x481600000, mbox +0x8000, sart 0x485c50000,
# nvme 0x4c5cc0000, nvmmu 0x485cc0000.
from m1n1.setup import *

ANS, MBOX, SART, NVME, NVMMU = 0x481600000, 0x481608000, 0x485c50000, 0x4c5cc0000, 0x485cc0000

def rd(name, addr, w=32):
    try:
        v = p.read64(addr) if w == 64 else p.read32(addr)
        print(f"  {name:22s} {addr:#x} = {v:#x}", flush=True)
    except Exception as e:
        print(f"  {name:22s} {addr:#x} FAIL {type(e).__name__}: {e}", flush=True)

print("== ASC")
rd("CPU_CONTROL", ANS + 0x44); rd("CPU_STATUS", ANS + 0x48)
print("== mailbox (control regs only: reading RECV pops the FIFO)")
rd("A2I_CONTROL", MBOX + 0x110); rd("I2A_CONTROL", MBOX + 0x114)
print("== NVMe")
rd("CAP", NVME + 0x0, 64); rd("VS", NVME + 0x8); rd("CC", NVME + 0x14); rd("CSTS", NVME + 0x1c)
rd("AQA", NVME + 0x24); rd("ASQ", NVME + 0x28, 64); rd("ACQ", NVME + 0x30, 64)
rd("BOOT_STATUS", NVME + 0x1300); rd("IOSQ_REG", NVME + 0x1200, 64); rd("IOCQ_REG", NVME + 0x1208, 64)
rd("MAX_PEND", NVME + 0x1210)
print("== NVMMU")
rd("NUM_TCBS", NVMMU + 0x28100); rd("ASQ_TCB", NVMMU + 0x28108, 64); rd("IOSQ_TCB", NVMMU + 0x28110, 64)
rd("LSQ_CTRL(nvmmu)", NVMMU + 0x24908)
print("== SART: config[16] @0, then v3 paddr@0x40/size@0x80 or v4 paddr@0x60/size@0xc0")
for o in range(0, 0x100, 4):
    rd(f"sart+{o:#x}", SART + o)
