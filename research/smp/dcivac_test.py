#!/usr/bin/env python3
# Reproduce U-Boot's invalidate_dcache_range() with MMU off, under m1n1's exception handler.
# Usage: dcivac_test.py <start> <end> [mmu_off=1] [code_addr]
import sys
from m1n1.setup import *
from m1n1.asm import ARMAsm

start, end = int(sys.argv[1], 0), int(sys.argv[2], 0)
mmu_off = len(sys.argv) < 4 or sys.argv[3] != "0"

SRC = f"""
    mrs x9, sctlr_el2
    mov x11, #{0x1005 if mmu_off else 0}
    bic x10, x9, x11
    dsb sy
    msr sctlr_el2, x10
    isb
    mov x12, x0                 // start
1:  dc ivac, x12
    add x12, x12, #64
    cmp x12, x1
    b.lo 1b
    dsb sy
    msr sctlr_el2, x9
    isb
    mov x0, #0x55
    ret
"""

addr = int(sys.argv[4], 0) if len(sys.argv) > 4 else u.heap.memalign(0x4000, 0x4000)
code = ARMAsm(SRC, addr)
iface.writemem(addr, code.data)
p.dc_cvau(addr, len(code.data))
p.ic_ivau(addr, len(code.data))
print(f"dc ivac {start:#x}..{end:#x} mmu_off={mmu_off} code@{addr:#x}")
print(f"returned {p.call(addr, start, end):#x}")
