#!/usr/bin/env python3
# Trace N1 stage-1 image reads: map entries as the firmware faults on them.
# n1trace.py FIRST_RUN [MAX_ITER] ; state in logs/n1-trace.txt
import re, struct, subprocess, sys, os
HOME = os.path.expanduser('~')
img = open(HOME + '/m1n1-env/freebsd/mfs/boot/firmware/apple/j815-ftab.bin', 'rb').read()
ents = []; i = 0x30
while True:
    t, o, l, z = struct.unpack_from('<4sIII', img, i)
    if o == 0 or o > len(img): break
    ents.append((t.decode('latin1'), o, l)); i += 16
PG = 0x4000; LO, HI = 0x4000, 0x2078000
mapped = set(range(0x1944000, 0x194c000, PG))   # wfrd (runs 92-93)
order = ['wfrd']
run = int(sys.argv[1]); left = int(sys.argv[2]) if len(sys.argv) > 2 else 60
log = open(HOME + '/m1n1-env/logs/n1-trace.txt', 'a')
while left > 0:
    holes = []; cur = None
    for pg in range(LO, HI, PG):
        if pg in mapped:
            if cur is not None: holes.append((cur, pg)); cur = None
        elif cur is None: cur = pg
    if cur is not None: holes.append((cur, HI))
    spec = ', '.join('{ %#x, %#x }' % h for h in holes)
    if len(holes) > 200: print('too many holes'); break
    out = subprocess.run([HOME + '/m1n1-env/freebsd/n1probe.sh', str(run), spec],
                         capture_output=True, text=True).stdout
    m = re.search(r'image at (0x[0-9a-f]+)', out)
    f = re.search(r'DART SID 1 status (0x[0-9a-f]+) address ([0-9a-f]+):([0-9a-f]+)', out)
    if not m:
        log.write('run %d: no probe line\n%s\n' % (run, out)); log.flush(); run += 1; left -= 1; continue
    if not f:
        log.write('run %d: NO FAULT; order %s\n' % (run, ' '.join(order))); log.flush(); break
    off = (int(f[2], 16) << 32 | int(f[3], 16)) - int(m[1], 16)
    e = [x for x in ents if x[1] <= off < x[1] + max(x[2], 1)]
    name = e[0][0] if e else '?'
    log.write('run %d: fault %#x off %#x in %s\n' % (run, int(f[1], 16), off, name)); log.flush()
    if not e or not (LO <= off < HI):
        log.write('outside probe range; stop\n'); break
    o, l = e[0][1], e[0][2]
    for pg in range(o & ~(PG - 1), o + l, PG): mapped.add(pg)
    if name not in order: order.append(name)
    run += 1; left -= 1
log.write('order: %s\n' % ' '.join(order)); log.close()
