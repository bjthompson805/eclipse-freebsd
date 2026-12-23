#!/usr/bin/env python3
# Stitch an IMG4 manifest into an rkosftab the way macOS's ACFUFTABFile does ("setManifestToTopOnData"):
# manifest right after the entry table, files moved down by its size, header 0x10/0x14 = offset/size.
# Usage: ftab_stitch.py <ftab> <im4m> <out>
import struct, sys
d, m = open(sys.argv[1], "rb").read(), open(sys.argv[2], "rb").read()
assert d[0x20:0x28] == b"rkosftab" and d[0x10:0x18] == bytes(8)
n = struct.unpack_from("<I", d, 0x28)[0]
top = 0x30 + 16 * n
out = bytearray(d[:top])
for i in range(n):
    tag, off, ln, pad = struct.unpack_from("<4sIII", d, 0x30 + 16 * i)
    struct.pack_into("<4sIII", out, 0x30 + 16 * i, tag, off + len(m), ln, pad)
struct.pack_into("<II", out, 0x10, top, len(m))
out += m + d[top:]
open(sys.argv[3], "wb").write(out)
print(f"manifest {len(m)} bytes at {top:#x}, image {len(out)} bytes")
