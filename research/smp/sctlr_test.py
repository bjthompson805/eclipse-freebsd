#!/usr/bin/env python3
# Reproduce U-Boot's icache_enable() with MMU off, under m1n1's exception handler.
# Usage: sctlr_test.py [run_addr]   (no addr: run from m1n1 heap)
import sys
from m1n1.setup import *
from m1n1.asm import ARMAsm

SRC = """
    mrs x9, sctlr_el2
    mov x11, #0x1005            // I | C | M
    bic x10, x9, x11
    dsb sy
    msr sctlr_el2, x10          // MMU + caches off (U-Boot's starting state)
    isb
    ic ialluis
    isb
    orr x10, x10, #0x1000       // icache_enable(): set I
    msr sctlr_el2, x10
    isb
    nop
    nop
    mov x0, #0x55
    msr sctlr_el2, x9           // restore m1n1's SCTLR
    isb
    ret
"""

if len(sys.argv) > 1:
    addr = int(sys.argv[1], 0)
else:
    addr = u.heap.memalign(0x4000, 0x4000)
code = ARMAsm(SRC, addr)
iface.writemem(addr, code.data)
p.dc_cvau(addr, len(code.data))
p.ic_ivau(addr, len(code.data))
print(f"running at {addr:#x} ({len(code.data)} bytes)")
print(f"returned {p.call(addr):#x}")
