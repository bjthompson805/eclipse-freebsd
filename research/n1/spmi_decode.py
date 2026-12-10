import re, sys
f = sys.argv[1]; stop = int(sys.argv[2]) if len(sys.argv) > 2 else 10**9
pend = []; cur = None
for n, l in enumerate(open(f, errors="replace"), 1):
    if n > stop: break
    if "[n1ipc] handshake" in l or "0xb82010008" in l and "= 0x2" in l:
        print(f"{n}: --- {l.strip()[:80]}")
    m = re.search(r"W\.4\s+0x388714210 .*= (0x[0-9a-f]+)", l)
    if not m: continue
    v = int(m.group(1), 16)
    if cur and cur["left"] > 0:
        cur["data"] += v.to_bytes(4, "little"); cur["left"] -= 4
        if cur["left"] <= 0:
            print(f'{cur["n"]}: slave {cur["s"]:#x} {cur["op"]} reg {cur["reg"]:#06x} = {cur["data"][:cur["size"]].hex()}')
            cur = None
        continue
    op = v & 0xff; s = (v >> 8) & 0xf; reg = v >> 16
    if 0x30 <= op <= 0x37: name, size = "EXT_WRITEL", (op & 7) + 1
    elif op <= 0x0f: name, size = "EXT_WRITE", (op & 0xf) + 1
    elif 0x40 <= op <= 0x5f: name, size = "WRITE", 0
    elif op >= 0x80: name, size = "ZERO_WRITE", 0
    else: continue  # reads
    if size:
        cur = dict(n=n, s=s, op=name, reg=reg, size=size, left=size, data=b"")
    else:
        print(f"{n}: slave {s:#x} {name} op {op:#x} extra {reg:#x}")
