#!/usr/bin/env python3
# The slide of the dyld shared cache in a crashed process, from its logged
# addresses alone ("fatal signal N at pc ... lr ...", "frame N ..."): every
# return address must follow a call, and with -t the pc must be a trap (brk).
# Prints the slides that fit, and the addresses without it.
# Usage: dsc_slide.py [-t PC] <cache> <return address>...
import glob, mmap, os, struct, sys

args = sys.argv[1:]
pc = None
if args[0] == "-t":
    pc = int(args[1], 0)
    args = args[2:]
cache, rets = args[0], [int(a, 0) for a in args[1:]]
maps = []
for f in [cache] + sorted(glob.glob(cache + ".*")):
    if f.endswith((".map", ".atlas", ".symbols")):
        continue
    m = mmap.mmap(os.open(f, os.O_RDONLY), 0, prot=mmap.PROT_READ)
    mo, mc = struct.unpack_from("<II", m, 0x10)
    for i in range(mc):
        maps.append(struct.unpack_from("<QQQ", m, mo + 32 * i) + (m,))


def insn(va):
    for a, size, off, m in maps:
        if a <= va < a + size:
            return struct.unpack_from("<I", m, off + va - a)[0]
    return 0


def call(w):
    return (w & 0xfc000000 == 0x94000000 or      # bl
            w & 0xfffffc1f == 0xd63f0000 or      # blr
            w & 0xfefff800 == 0xd63f0800)        # blraa, blrab (and z forms)


for slide in range(0, 0x20000000, 0x4000):
    if pc is not None and insn(pc - slide) & 0xffe0001f != 0xd4200000:
        continue
    if all(call(insn(r - 4 - slide)) for r in rets):
        print("slide %#x:" % slide, *["%#x" % (a - slide)
              for a in ([pc] if pc is not None else []) + rets])
