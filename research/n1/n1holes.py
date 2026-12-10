#!/usr/bin/env python3
# n1holes.py "map:name,name" "hole:lo-hi,..." -> hole spec (16 KiB pages) for n1probe.sh
# Pages of the named entries (plus header < 0x4000 and everything >= 0x2078000) are mapped,
# minus the explicit holes.
import struct, sys, os
img = open(os.path.expanduser('~/m1n1-env/freebsd/mfs/boot/firmware/apple/j815-ftab.bin'), 'rb').read()
ents = {}; i = 0x30
while True:
    t, o, l, z = struct.unpack_from('<4sIII', img, i)
    if o == 0 or o > len(img): break
    ents[t.decode('latin1')] = (o, l); i += 16
PG = 0x4000; LO, HI = 0x4000, 0x2078000
mapped = set()
for name in sys.argv[1].split(','):
    if name == '*':
        mapped |= set(range(LO, HI, PG)); continue
    o, l = ents[name]
    mapped |= set(range(o & ~(PG - 1), o + l, PG))
for h in (sys.argv[2].split(',') if len(sys.argv) > 2 and sys.argv[2] else []):
    a, b = (int(x, 16) for x in h.split('-'))
    mapped -= set(range(a & ~(PG - 1), b, PG))
holes = []; cur = None
for pg in range(LO, HI, PG):
    if pg in mapped:
        if cur is not None: holes.append((cur, pg)); cur = None
    elif cur is None: cur = pg
if cur is not None: holes.append((cur, HI))
print(', '.join('{ %#x, %#x }' % h for h in holes))
