"""pgdump.py FILE.pg...: pvgpucap's PG command streams, named with
pgops.txt (next to this file).  A stream is a chunk {u32 total size, u32
0}, then commands {u32 opcode, u32 size (these 8 bytes included),
payload}; the payload's first words are shown.  Commands name objects by
the driver's object refs (pipeline states, buffers, textures, samplers),
not by IOGPU resource IDs."""
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
names = {}
for l in open(os.path.join(HERE, 'pgops.txt')):
    p = l.split(None, 2)
    if not p or p[0].startswith('#') or p[0] == '?':
        continue
    names.setdefault(int(p[0], 16), p[2].strip().replace('PGSerializer', '')
                     .replace(' (via helper)', ''))

for path in sys.argv[1:]:
    d = open(path, 'rb').read()
    total = struct.unpack_from('<I', d, 0)[0]
    print('== %s: %d bytes, chunk %d' % (os.path.basename(path), len(d),
                                         total))
    off = 8
    while off + 8 <= min(len(d), total):
        op, size = struct.unpack_from('<II', d, off)
        if size < 8:
            print('  %#06x: opcode %#x size %d: stop' % (off, op, size))
            break
        n = (size - 8) // 4
        words = struct.unpack_from('<%dI' % min(n, 8), d, off + 8)
        print('  %#06x: %#05x %-48.48s %4d  %s%s' % (
            off, op, names.get(op, '?'), size,
            ' '.join('%x' % w for w in words), ' ...' if n > 8 else ''))
        off += size
