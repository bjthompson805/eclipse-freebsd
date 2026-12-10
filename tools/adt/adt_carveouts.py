#!/usr/bin/env python3
# Read-only: print the live ADT /chosen/carveout-memory-map and memory-map.
from m1n1.setup import *
for path in ("/chosen/carveout-memory-map", "/chosen/memory-map"):
    node = u.adt[path]
    rows = []
    for name, v in node._properties.items():
        if isinstance(v, bytes) and len(v) == 16:
            v = (int.from_bytes(v[:8], "little"), int.from_bytes(v[8:], "little"))
        if isinstance(v, (list, tuple)) and len(v) == 2 and all(isinstance(x, int) for x in v) and v[0]:
            rows.append((v[0], v[1], name))
    print(f"== {path}")
    for a, s, n in sorted(rows):
        print(f"{a:x}-{a + s - 1:x} {n} {s >> 10} KiB")
