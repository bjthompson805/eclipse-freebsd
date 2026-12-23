#!/usr/bin/env python3
# Probe which system registers hv_start() touches are implemented (readable) on this CPU.
import sys
from m1n1.setup import *
from m1n1.sysreg import *

REGS = ["VMPIDR_EL2", "HCR_EL2", "HACR_EL2", "VTCR_EL2", "VTTBR_EL2", "MDCR_EL2", "MDSCR_EL1",
        "AMX_CTL_EL2", "APVMKEYLO_EL2", "APVMKEYHI_EL2", "APSTS_EL12", "ACTLR_EL2", "ACTLR_EL12",
        "CNTHCTL_EL2", "SPRR_CONFIG_EL1", "GXF_CONFIG_EL1", "AGTCNTRDIR_EL1", "AGTCNTRDIR_EL12",
        "VBAR_EL1"]
for r in REGS:
    try:
        v = u.mrs(r, silent=True)
        print(f"  ok  {r:20s} {v:#x}")
    except Exception as e:
        print(f"FAIL  {r:20s} {type(e).__name__}: {e}")
