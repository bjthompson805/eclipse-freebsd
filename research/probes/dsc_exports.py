#!/usr/bin/env python3
# List a dylib's exported symbols in a (split) dyld shared cache, sorted by address.
# Usage: dsc_exports.py <cache> <the dylib's __TEXT vmaddr, from the cache's .map> [regex]
# With dsc_dis.py this names the functions to disassemble.
import glob, mmap, os, re, struct, sys

cache, text = sys.argv[1], int(sys.argv[2], 0)
want = re.compile(sys.argv[3] if len(sys.argv) > 3 else "")
maps = []
for f in [cache] + sorted(glob.glob(cache + ".*")):
    if f.endswith((".map", ".atlas", ".symbols")):
        continue
    m = mmap.mmap(os.open(f, os.O_RDONLY), 0, prot=mmap.PROT_READ)
    mo, mc = struct.unpack_from("<II", m, 0x10)
    for i in range(mc):
        maps.append(struct.unpack_from("<QQQ", m, mo + 32 * i) + (m,))


def read(va, n):
    for a, sz, fo, m in maps:
        if a <= va < a + sz:
            return m[fo + va - a:fo + va - a + n]
    raise SystemExit(f"{va:#x} is not in the cache")


ncmds, sizeofcmds = struct.unpack_from("<II", read(text, 32), 16)
cmds, off = read(text + 32, sizeofcmds), 0
trie = linkedit = None
for _ in range(ncmds):
    cmd, size = struct.unpack_from("<II", cmds, off)
    if cmd == 0x19 and cmds[off + 8:off + 24].rstrip(b"\0") == b"__LINKEDIT":
        vm, _, fo = struct.unpack_from("<QQQ", cmds, off + 24)
        linkedit = vm - fo
    elif cmd == 0x80000033:  # LC_DYLD_EXPORTS_TRIE
        trie = struct.unpack_from("<II", cmds, off + 8)
    elif cmd in (0x22, 0x80000022) and trie is None:  # LC_DYLD_INFO: export_off, export_size
        trie = struct.unpack_from("<II", cmds, off + 40)
    off += size
t = read(linkedit + trie[0], trie[1])


def uleb(p):
    v = s = 0
    while True:
        b = t[p]
        p += 1
        v |= (b & 127) << s
        s += 7
        if b < 128:
            return v, p


out, todo = [], [(0, b"")]
while todo:
    p, name = todo.pop()
    n, p = uleb(p)
    kids = p + n
    if n:
        flags, q = uleb(p)
        if not flags & 8:  # not a re-export
            out.append((text + uleb(q)[0], name.decode()))
    p = kids + 1
    for _ in range(t[kids]):
        e = t.index(b"\0", p)
        child, q = uleb(e + 1)
        todo.append((child, name + t[p:e]))
        p = q
for a, n in sorted(out):
    if want.search(n):
        print(f"{a:x} {n}")
