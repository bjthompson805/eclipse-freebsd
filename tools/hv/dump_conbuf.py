#!/usr/bin/env python3
# After an HV crash that left m1n1 in its panic proxy: print the tail of its console ring buffer
# (the panic text that never made it over USB) and the HV breadcrumbs.
# Usage: dump_conbuf.py <m1n1 base> [m1n1.elf]
import os, sys, subprocess
from m1n1.proxy import *
from m1n1.proxyutils import *
from m1n1.utils import *

base = int(sys.argv[1], 0)
elf = sys.argv[2] if len(sys.argv) > 2 else os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "../../boot/m1n1/build/m1n1.elf")
syms = {}
for l in subprocess.run(["llvm-nm", elf], capture_output=True, text=True).stdout.splitlines():
    a, _, n = l.split(maxsplit=2) if len(l.split()) == 3 else (None, None, None)
    if n:
        syms[n] = int(a, 16)

iface = UartInterface()
p = M1N1Proxy(iface, debug=False)
live_base = p.get_base()
if live_base != base:
    sys.exit(f"Capture unavailable: live proxy base {live_base:#x}, expected {base:#x}")

SIZE = 8192
wp = p.read64(base + syms["con_wp"])
print(f"con_wp = {wp}")
if wp == 0:
    sys.exit("Capture unavailable: console ring is empty")
buf = iface.readmem(base + syms["con_buf"], SIZE)
n = min(wp, SIZE)
start = (wp - n) % SIZE
text = (buf[start:] + buf[:start])[-n:] if wp >= SIZE else buf[:wp]
print("----- console tail -----")
print(text.decode(errors="replace")[-6000:])
print("----- HV breadcrumbs -----")
for cpu in range(10):
    v = p.read64(base + syms["hv_wdt_breadcrumbs"] + 8 * cpu)
    s = "".join(chr((v >> i) & 0xff) for i in range(56, -1, -8) if (v >> i) & 0xff)
    c = p.read64(base + syms["hv_secondary_crumb"] + 8 * cpu)
    print(f"cpu{cpu}: wdt crumbs '{s}' secondary_crumb {c}")
