#!/usr/bin/env python3
# Step-by-step reproduction of hypervisor guest entry on M5.
# Usage: hvstep.py <step>
#   1: el1_call a function returning 0x42 (plain EL1 entry, TGE cleared)
#   2: hv_init() + identity stage-2 map of RAM, then el1_call
#   3: step 2 + Python HV.init() sysreg setup (HCR tweaks, HACR traps, MDCR, ACTLR)
import sys
from m1n1.setup import *
from m1n1.asm import ARMAsm

step = int(sys.argv[1])

def load(src):
    addr = u.heap.memalign(0x4000, 0x4000)
    code = ARMAsm(src, addr)
    iface.writemem(addr, code.data)
    p.dc_cvau(addr, len(code.data))
    p.ic_ivau(addr, len(code.data))
    return addr

print(f"HCR_EL2 before: {u.mrs(HCR_EL2):#x}")
if step == 1:
    f = load("mov x0, #0x42\nret")
    print(f"step 1: el1_call → {p.el1_call(f):#x}")
elif step >= 2:
    from m1n1.hv import HV
    f = load("mov x0, #0x42\nret")
    p.hv_sptm_set_mode(0)
    p.hv_init()
    print(f"after hv_init: HCR={u.mrs(HCR_EL2):#x} VTCR={u.mrs(VTCR_EL2):#x} VTTBR={u.mrs(VTTBR_EL2):#x} CNTHCTL={u.mrs(CNTHCTL_EL2):#x}")
    ram = u.adt["/chosen"].dram_base, u.adt["/chosen"].dram_size
    assert p.hv_map(ram[0], ram[0] | HV.PTE_ATTRIBUTES | HV.PTE_VALID, ram[1], 1) >= 0
    print(f"mapped RAM {ram[0]:#x}+{ram[1]:#x}")
    if step >= 3:
        hcr = HCR(u.mrs(HCR_EL2))
        hcr.TACR = 1; hcr.TIDCP = 0; hcr.TVM = 0; hcr.FMO = 1; hcr.IMO = 0; hcr.TTLBOS = 1
        u.msr(HCR_EL2, hcr.value)
        hacr = HACR(0)
        hacr.TRAP_CTRR = 1; hacr.TRAP_EHID = 1; hacr.TRAP_HID = 1; hacr.TRAP_ACC = 1
        hacr.TRAP_IPI = 1; hacr.TRAP_SERROR_INFO = 1; hacr.TRAP_PM = 1
        u.msr(HACR_EL2, hacr.value)
        mdcr = MDCR(0); mdcr.TDE = 1; mdcr.TDA = 1; mdcr.TDOSA = 1; mdcr.TDRA = 1
        u.msr(MDCR_EL2, mdcr.value)
        u.msr(MDSCR_EL1, MDSCR(MDE=1).value)
        actlr = ACTLR(u.mrs(ACTLR_EL12)); actlr.EnMDSB = 1; u.msr(ACTLR_EL12, actlr.value)
        print(f"step 3 regs: HCR={u.mrs(HCR_EL2):#x} HACR={u.mrs(HACR_EL2):#x} MDCR={u.mrs(MDCR_EL2):#x}")
    print(f"step {step}: el1_call → {p.el1_call(f):#x}")
print(f"HCR_EL2 after: {u.mrs(HCR_EL2):#x}")
