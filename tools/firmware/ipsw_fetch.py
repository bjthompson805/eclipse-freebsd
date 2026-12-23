#!/usr/bin/env python3
# Fetch single members of a remote IPSW (zip/zip64) with HTTP range requests.
# Usage: ipsw_fetch.py <url> list [substring] | get <member> <outfile>
import sys, struct, zlib, urllib.request

def rng(url, start, end):
    r = urllib.request.Request(url, headers={"Range": f"bytes={start}-{end}"})
    return urllib.request.urlopen(r).read()

def central_dir(url):
    size = int(urllib.request.urlopen(urllib.request.Request(url, method="HEAD")).headers["Content-Length"])
    tail = rng(url, size - 65536, size - 1)
    i = tail.rfind(b"PK\x06\x06")                       # zip64 EOCD
    if i >= 0:
        cd_size, cd_off = struct.unpack_from("<QQ", tail, i + 40)
    else:
        i = tail.rfind(b"PK\x05\x06")
        cd_size, cd_off = struct.unpack_from("<II", tail, i + 12)
    cd = rng(url, cd_off, cd_off + cd_size - 1)
    ents, p = [], 0
    while cd[p:p + 4] == b"PK\x01\x02":
        meth, = struct.unpack_from("<H", cd, p + 10)
        csz, usz = struct.unpack_from("<II", cd, p + 20)
        nl, xl, cl = struct.unpack_from("<HHH", cd, p + 28)
        off, = struct.unpack_from("<I", cd, p + 42)
        name = cd[p + 46:p + 46 + nl].decode()
        x = cd[p + 46 + nl:p + 46 + nl + xl]
        q = 0
        while q + 4 <= len(x):                          # zip64 extra field
            hid, hl = struct.unpack_from("<HH", x, q)
            if hid == 1:
                vals, r = [], q + 4
                for cond in (usz == 0xffffffff, csz == 0xffffffff, off == 0xffffffff):
                    if cond:
                        vals.append(struct.unpack_from("<Q", x, r)[0]); r += 8
                    else:
                        vals.append(None)
                usz = vals[0] or usz; csz = vals[1] or csz; off = vals[2] or off
            q += 4 + hl
        ents.append((name, meth, csz, usz, off))
        p += 46 + nl + xl + cl
    return ents

url, cmd = sys.argv[1], sys.argv[2]
ents = central_dir(url)
if cmd == "list":
    for n, m, c, s, o in ents:
        if len(sys.argv) < 4 or sys.argv[3].lower() in n.lower():
            print(f"{s:12d} {n}")
else:
    n, m, c, s, o = next(e for e in ents if e[0] == sys.argv[3])
    h = rng(url, o, o + 29)
    nl, xl = struct.unpack_from("<HH", h, 26)
    data = rng(url, o + 30 + nl + xl, o + 30 + nl + xl + c - 1)
    if m == 8:
        data = zlib.decompress(data, -15)
    open(sys.argv[4], "wb").write(data)
    print(f"wrote {len(data)} bytes")
