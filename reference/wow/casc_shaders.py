"""Stage 0 probe: find WoW: Forever's Metal shader files in the root manifest and fetch a few.

usage: python3 -I casc_shaders.py <cache dir (out/.wowupd-cache)> <work dir> <listfile.csv>
"""
import hashlib, os, struct, sys, urllib.request, zlib

cache, work, listfile = sys.argv[1:4]
os.makedirs(work, exist_ok=True)

def cfg(h):
    t = open(f"{cache}/config/{h[:2]}/{h[2:4]}/{h}").read()
    return {k.strip(): v.split() for k, _, v in (l.partition(" = ") for l in t.splitlines()) if _}

build = cfg("7a16decda3672d84db0d34d0784fda98")
cdncfg = cfg("3749c752057dd3785e7da3575d7915c2")

def table(url):
    rows = [l for l in urllib.request.urlopen(url).read().decode().splitlines() if l and not l.startswith("#")]
    cols = [c.split("!")[0] for c in rows[0].split("|")]
    return [dict(zip(cols, r.split("|"))) for r in rows[1:]]

cdn = next(r for r in table("https://us.version.battle.net/v2/products/wowf/cdns") if r["Name"] == "us")
host, path = cdn["Hosts"].split()[0], cdn["Path"]

def fetch(h, rng=None, suffix=""):
    req = urllib.request.Request(f"http://{host}/{path}/data/{h[:2]}/{h[2:4]}/{h}{suffix}")
    if rng:
        req.add_header("Range", f"bytes={rng[0]}-{rng[0] + rng[1] - 1}")
    return urllib.request.urlopen(req).read()

def cached(name, get):
    p = f"{work}/{name}"
    if not os.path.exists(p):
        open(p, "wb").write(get())
    return open(p, "rb").read()

def blte(b):
    assert b[:4] == b"BLTE", b[:4]
    hs = int.from_bytes(b[4:8], "big")
    if hs == 0:
        sizes, pos = [len(b) - 8], 8
    else:
        n = int.from_bytes(b[9:12], "big")
        sizes = [int.from_bytes(b[12 + 24 * i:16 + 24 * i], "big") for i in range(n)]
        pos = hs
    out = bytearray()
    for s in sizes:
        c = b[pos:pos + s]; pos += s
        m = c[:1]
        if m == b"N": out += c[1:]
        elif m == b"Z": out += zlib.decompress(c[1:])
        elif m == b"E": raise ValueError("encrypted")
        else: raise ValueError(f"mode {m}")
    return bytes(out)

enc = blte(cached("encoding.blte", lambda: fetch(build["encoding"][1])))

def enc_lookup(wanted):
    cpage = int.from_bytes(enc[5:7], "big") * 1024
    ccount = int.from_bytes(enc[9:13], "big")
    espec = int.from_bytes(enc[18:22], "big")
    pos = 22 + espec + ccount * 32
    out = {}
    for _ in range(ccount):
        page = enc[pos:pos + cpage]; pos += cpage
        at = 0
        while at + 22 <= len(page) and page[at]:
            n = page[at]
            ck = page[at + 6:at + 22]
            if ck in wanted:
                out[ck] = page[at + 22:at + 38]
            at += 22 + 16 * n
    return out

root_ck = bytes.fromhex(build["root"][0])
root_ek = enc_lookup({root_ck})[root_ck]
root = blte(cached("root.blte", lambda: fetch(root_ek.hex())))

# Root manifest (MFST): blocks of (count, flags), FileDataID deltas, content keys, optional name hashes.
assert root[:4] == b"TSFM", root[:4]
hsize, version = struct.unpack_from("<II", root, 4)
if hsize < 1000:  # 10.1.7+ header
    total, named = struct.unpack_from("<II", root, 12)
    pos = hsize
else:
    version = 0
    total, named = struct.unpack_from("<II", root, 4)
    pos = 12
allow_unnamed = total != named
files = {}  # fdid -> (ckey, content flags, locale)
while pos < len(root):
    if version >= 2:
        n, locale, f1, f2 = struct.unpack_from("<IIII", root, pos)
        f3 = root[pos + 16]
        content = f1 | f2 | (f3 << 17)
        pos += 17
    else:
        n, content, locale = struct.unpack_from("<III", root, pos)
        pos += 12
    deltas = struct.unpack_from(f"<{n}i", root, pos); pos += 4 * n
    ckeys = [root[pos + 16 * i:pos + 16 * i + 16] for i in range(n)]; pos += 16 * n
    if not (allow_unnamed and content & 0x10000000):
        pos += 8 * n
    fid = -1
    for d, ck in zip(deltas, ckeys):
        fid += 1 + d
        files.setdefault(fid, []).append((ck, content, locale))
print(f"root v{version}: {total} files, {len(files)} FileDataIDs, ended at {pos}/{len(root)}")

names = {}
for line in open(listfile, encoding="utf-8", errors="replace"):
    fid, _, name = line.strip().partition(";")
    if name.lower().startswith("shaders/"):
        names[int(fid)] = name
dirs = {}
for fid, name in names.items():
    d = "/".join(name.split("/")[:3])
    dirs.setdefault(d, [0, 0])
    dirs[d][0] += 1
    dirs[d][1] += fid in files
print("shader folders (listfile entries, present in this build):")
for d in sorted(dirs):
    print(f"  {d:<40} {dirs[d][0]:>6} {dirs[d][1]:>6}")

# Fetch a few Metal shaders: pick present files under a folder that looks like Metal.
metal = sorted(fid for fid, n in names.items() if fid in files and ("/mtl" in n.lower() or "metal" in n.lower()))
print(f"{len(metal)} Metal-looking shader files present")
pick = metal[:: max(1, len(metal) // 6)][:6]
want = {files[f][0][0]: f for f in pick}
ekeys = enc_lookup(set(want))
need = {ek: ck for ck, ek in ekeys.items()}
idxdir = f"{cache}/indices"
loc = {}
for a in cdncfg["archives"]:
    b = open(f"{idxdir}/{a}.index", "rb").read()
    for ek in need:
        i = b.find(ek)
        while i >= 0:
            if i % 4096 % 24 == 0:  # 16 key + 4 size + 4 offset entries in 4 KiB blocks
                size, off = struct.unpack_from(">II", b, i + 16)
                loc[ek] = (a, off, size)
                break
            i = b.find(ek, i + 1)
    if len(loc) == len(need):
        break
for ek, ck in need.items():
    fid = want[ck]
    if ek not in loc:
        print(f"{fid} {names[fid]}: not found in archives"); continue
    a, off, size = loc[ek]
    data = blte(fetch(a, (off, size)))
    out = f"{work}/shader-{fid}.bin"
    open(out, "wb").write(data)
    print(f"{fid} {names[fid]} flags={[hex(c) for _, c, _ in files[fid]]} {len(data)} bytes -> {out}")
    print("   head:", data[:64])
