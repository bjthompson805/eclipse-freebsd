"""Fetch every Metal (mtl_1_1) shader file in this build and count AIR vs source permutations.

usage: python3 -I tally_metal.py <cache dir> <work dir> <listfile.csv>
Reuses encoding.blte/root.blte that casc_shaders.py left in <work dir>.
"""
import bisect, os, struct, sys, zlib
sys.argv = sys.argv[:4]
cache, work, listfile = sys.argv[1:4]

# Reuse casc_shaders.py's helpers without running its probe: exec up to the probe section.
src = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "casc_shaders.py")).read()
exec(src.split("names = {}")[0])

names = {}
for line in open(listfile, encoding="utf-8", errors="replace"):
    fid, _, name = line.strip().partition(";")
    if "/mtl_1_1/" in name.lower():
        names[int(fid)] = name
present = {f: n for f, n in names.items() if f in files}
ck2f = {files[f][0][0]: f for f in present}
ekeys = enc_lookup(set(ck2f))
need = set(ekeys.values())

loc = {}
for a in cdncfg["archives"]:
    b = open(f"{cache}/indices/{a}.index", "rb").read()
    nb = (len(b) - 28) // (4096 + 16 + 8)
    last = [b[nb * 4096 + 16 * i: nb * 4096 + 16 * i + 16] for i in range(nb)]
    for ek in list(need):
        i = bisect.bisect_left(last, ek)
        if i == nb:
            continue
        blk = b[i * 4096:(i + 1) * 4096]
        for at in range(0, 4096 - 23, 24):
            if blk[at:at + 16] == ek:
                size, off = struct.unpack_from(">II", blk, at + 16)
                loc[ek] = (a, off, size); need.discard(ek)
                break
    if not need:
        break
print(f"{len(present)} mtl_1_1 files present, {len(loc)} located, {len(need)} not in archives")

def unzip_all(b):
    out, i = bytearray(), 0
    while True:
        i = b.find(b"\x78", i)
        if i < 0:
            return bytes(out)
        if b[i + 1:i + 2] in (b"\x9c", b"\xda", b"\x01", b"\x5e"):
            try:
                d = zlib.decompressobj(); o = d.decompress(b[i:])
                if d.eof and len(o) > 0:
                    out += o; i = len(b) - len(d.unused_data); continue
            except zlib.error:
                pass
        i += 1

tot = {"air": 0, "src": 0}
by_stage = {}
src_only_files = []
for ck, f in ck2f.items():
    ek = ekeys[ck]
    if ek not in loc:
        continue
    a, off, size = loc[ek]
    p = f"{work}/mtl/{f}.bls"
    if not os.path.exists(p):
        os.makedirs(f"{work}/mtl", exist_ok=True)
        open(p, "wb").write(blte(fetch(a, (off, size))))
    d = unzip_all(open(p, "rb").read())
    air, srcn = d.count(b"MTLB"), d.count(b"#include <metal_stdlib>")
    stage = present[f].split("/")[1]
    s = by_stage.setdefault(stage, [0, 0, 0])
    s[0] += 1; s[1] += air; s[2] += srcn
    tot["air"] += air; tot["src"] += srcn
    if srcn and not air:
        src_only_files.append(present[f])
print("stage      files  AIR-permutations  source-permutations")
for st, (n, a_, s_) in sorted(by_stage.items()):
    print(f"{st:<10} {n:>5} {a_:>17} {s_:>20}")
print("total", tot)
print(f"{len(src_only_files)} files with source only, e.g.:", src_only_files[:10])
