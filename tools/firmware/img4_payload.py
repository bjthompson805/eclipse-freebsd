#!/usr/bin/env python3
# img4_payload.py IN OUT : extract an IMG4/IM4P payload (raw bytes; lzfse/bvx2 left for the caller)
import sys
def der(b, p):
    tag = b[p]; l = b[p + 1]; p += 2
    if l & 0x80:
        n = l & 0x7f; l = int.from_bytes(b[p:p + n], "big"); p += n
    return tag, b[p:p + l], p + l
def seq(b):
    p, it = 0, []
    while p < len(b):
        t, v, p = der(b, p); it.append(v)
    return it
b = open(sys.argv[1], "rb").read()
_, top, _ = der(b, 0); it = seq(top)
if it[0] == b"IMG4":
    it = seq(it[1])
assert it[0] == b"IM4P", it[0]
print(it[1].decode(), len(it[3]), it[3][:4])
open(sys.argv[2], "wb").write(it[3])
