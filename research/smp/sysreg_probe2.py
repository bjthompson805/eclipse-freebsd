#!/usr/bin/env python3
# Probe the Apple sysregs used on the hypervisor FIQ/exit path, one at a time.
from m1n1.setup import *

REGS = {
    "PMCR0": (3, 1, 15, 0, 0), "PMSR": (3, 1, 15, 13, 0),
    "UPMCR0": (3, 7, 15, 0, 4), "UPMSR": (3, 7, 15, 6, 4), "UPMC0": (3, 7, 15, 7, 4),
    "VM_TMR_FIQ_ENA_EL2": (3, 5, 15, 1, 3), "IPI_SR_EL1": (3, 5, 15, 1, 1),
    "CNTP_CTL_EL02": (3, 5, 14, 2, 1), "CNTV_CTL_EL02": (3, 5, 14, 3, 1), "CNTVOFF_EL2": (3, 4, 14, 0, 3),
}
for name, enc in REGS.items():
    try:
        print(f"  ok  {name:20s} {u.mrs(enc, silent=True):#x}", flush=True)
    except Exception as e:
        print(f"FAIL  {name:20s} {type(e).__name__}: {e}", flush=True)
