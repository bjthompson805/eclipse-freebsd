# Rebuild beta ring memory from hv_trace_n1_bt.py diffs; print HCI tx/rx in order.
import re, sys
STRIDE = 0x114
mem, sizes = {}, {}
seen = set()
for line in open(sys.argv[1], errors="replace"):
    m = re.search(r"\[n1bt\] ring (\d+) base \S+ count (\d+)", line)
    if m:
        sizes[int(m[1])] = int(m[2])
    m = re.search(r"\[n1bt\] r(\d+) \+0x([0-9a-f]+): ([0-9a-f ]+)", line)
    if m:
        r, off, data = int(m[1]), int(m[2], 16), bytes.fromhex(m[3])
        buf = mem.setdefault(r, bytearray(0x8000))
        buf[off:off + len(data)] = data
        continue
    m = re.search(r"\[n1bt\] db ring (\d+) = 0x([0-9a-f]+)", line)
    if not m or not mem:
        continue
    # after each doorbell print any slot that holds a packet not printed yet
    for r, buf in sorted(mem.items()):
        for s in range(sizes.get(r, 0)):
            st = 0xa30 if r in (2, 8) else STRIDE; e = buf[st * s:st * (s + 1)]
            hdr = int.from_bytes(e[:4], "little")
            n, typ = hdr >> 8, hdr & 0xff
            done = e[15]
            if r in (1, 2, 3, 4, 5, 6) and typ == 2 or r >= 7 and done == 4:
                key = (r, s, bytes(e[:16 + n]))
                if key in seen:
                    continue
                seen.add(key)
                d = "tx" if r < 7 else "rx"
                print(f"{d} r{r} s{s} len {n}: {e[16:16 + n].hex(' ')}")
