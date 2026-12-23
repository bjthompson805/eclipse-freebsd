#!/usr/bin/env python3
# Print the install-manifest tags and executables of a Blizzard TACT product (read-only CDN fetches).
# Usage: python3 -I tools/tact_install_tags.py <product>   (e.g. wow, wowf, wow_classic, bna)
import struct, sys, urllib.request, zlib

def get(url):
    with urllib.request.urlopen(url, timeout=60) as r:
        return r.read()

def table(text):
    lines = [l for l in text.splitlines() if l and not l.startswith("#")]
    cols = [c.split("!")[0] for c in lines[0].split("|")]
    return [dict(zip(cols, l.split("|"))) for l in lines[1:]]

def blte(b):
    assert b[:4] == b"BLTE", b[:4]
    hsize = struct.unpack(">I", b[4:8])[0]
    if hsize == 0:
        chunks, pos = [(len(b) - 8, None)], 8
    else:
        n = int.from_bytes(b[9:12], "big")
        chunks = [struct.unpack(">II", b[12 + 24 * i:20 + 24 * i]) for i in range(n)]
        pos = hsize
    out = bytearray()
    for c in chunks:
        data = b[pos:pos + c[0]]; pos += c[0]
        if data[:1] == b"N": out += data[1:]
        elif data[:1] == b"Z": out += zlib.decompress(data[1:])
        else: raise SystemExit(f"unsupported BLTE mode {data[:1]!r}")
    return bytes(out)

product = sys.argv[1]
base = "https://us.version.battle.net/v2/products/" + product
ver = next(r for r in table(get(base + "/versions").decode()) if r["Region"] == "us")
cdn = next(r for r in table(get(base + "/cdns").decode()) if r["Name"] == "us")
host, path = cdn["Hosts"].split()[0], cdn["Path"]
h = ver["BuildConfig"]
bc = get(f"http://{host}/{path}/config/{h[:2]}/{h[2:4]}/{h}").decode()
cfg = dict(l.split(" = ", 1) for l in bc.splitlines() if " = " in l)
ekey = cfg["install"].split()[1]
m = blte(get(f"http://{host}/{path}/data/{ekey[:2]}/{ekey[2:4]}/{ekey}"))
assert m[:2] == b"IN", m[:2]
hsz = m[3]
ntags, nent = struct.unpack(">HI", m[4:10])
pos, tags = 10, []
masklen = (nent + 7) // 8
for _ in range(ntags):
    end = m.index(b"\0", pos); name = m[pos:end].decode(); pos = end + 1
    typ = struct.unpack(">H", m[pos:pos + 2])[0]; pos += 2
    tags.append((name, typ, m[pos:pos + masklen])); pos += masklen
ents = []
for _ in range(nent):
    end = m.index(b"\0", pos); name = m[pos:end].decode(errors="replace"); pos = end + 1 + hsz + 4
    ents.append(name)
print(f"{product} {ver['VersionsName']}: {nent} files, tags:", ", ".join(f"{n}({t})" for n, t, _ in tags))
def tagged(i): return [n for n, t, mk in tags if mk[i // 8] & (0x80 >> (i % 8))]
for i, name in enumerate(ents):
    low = name.lower()
    if low.endswith(".exe") or ("arm64" in low) or (low.endswith(".app") ) or "/contents/macos/" in low and low.count("/") <= 4:
        print(f"  {name}  [{', '.join(tagged(i))}]")
