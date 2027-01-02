#!/usr/bin/env python3
# The places in a range of a (split) arm64e dyld shared cache that call a function, directly or
# through a stub (adrp x16/x17; add; br, or one that loads a pointer).
# Usage: dsc_callers.py <cache> <start> <end> <function's address>...
# Name the results with darwin/tests/dladdrprobe (its BASE 0x180000000 for unslid addresses).
import glob, mmap, os, struct, sys
from array import array

cache = sys.argv[1]
start, end = int(sys.argv[2], 0), int(sys.argv[3], 0)
want = {int(a, 0) for a in sys.argv[4:]}
maps = []
for f in [cache] + sorted(glob.glob(cache + ".*")):
    if f.endswith((".map", ".atlas", ".symbols")):
        continue
    m = mmap.mmap(os.open(f, os.O_RDONLY), 0, prot=mmap.PROT_READ)
    mo, mc = struct.unpack_from("<II", m, 0x10)
    for i in range(mc):
        maps.append(struct.unpack_from("<QQQ", m, mo + 32 * i) + (m,))


def words(va, n):
    for a, sz, fo, m in maps:
        if a <= va < a + sz:
            n = min(n, a + sz - va)
            return array("I", m[fo + va - a:fo + va - a + (n & ~3)])
    return array("I")


def sext(v, bits):
    return v - (1 << bits) if v >> (bits - 1) else v


stubs = {}


def target(t):
    """Where a call to t ends up: t, or what the stub there jumps to."""
    if t not in stubs:
        r = t
        w = words(t, 12)
        if len(w) == 3 and w[0] & 0x9f00001e == 0x90000010:
            reg = w[0] & 31
            page = sext(((w[0] >> 5 & 0x7ffff) << 2) | (w[0] >> 29 & 3), 21) << 12
            if w[1] & 0xffc00000 == 0x91000000 and w[1] & 31 == reg and w[2] & 0xfffffc1f == 0xd61f0000:
                r = (t & ~0xfff) + page + (w[1] >> 10 & 0xfff)
            else:  # adrp; [add;] ldr: a pointer, stored as an offset (34 bits) in the cache
                off = 0
                if w[1] & 0xffc00000 == 0x91000000:
                    off = w[1] >> 10 & 0xfff
                    w = w[1:]
                if w[1] & 0xffc00000 == 0xf9400000:
                    p = words((t & ~0xfff) + page + off + ((w[1] >> 10 & 0xfff) << 3), 8)
                    if len(p) == 2:
                        r = 0x180000000 + ((p[1] << 32 | p[0]) & 0x3ffffffff)
        stubs[t] = r
    return stubs[t]


va = start
while va < end:
    w = words(va, min(end - va, 1 << 24))
    if not w:
        sys.exit(f"{va:#x} is not in the cache")
    for i, x in enumerate(w):
        if x & 0x7c000000 == 0x14000000:  # b, bl
            pc = va + 4 * i
            if target(pc + (sext(x & 0x3ffffff, 26) << 2)) in want:
                print(f"{pc:#x}")
    va += 4 * len(w)
