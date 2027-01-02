#!/usr/bin/env python3
# The images in macOS's icon cache (Library/Caches/com.apple.iconservices.store,
# *.isdata: 48 bytes, width and height as floats first, then RGBA half floats,
# premultiplied), oldest first, in one picture, with each row's first date.
# An icon drawn wrong once stays wrong there.  Files are only read.
# Usage: iconstore.py DIR WIDTH OUT.ppm [MAX [HOURS]]
# (WIDTH: of the icons, in pixels; HOURS: only those drawn in the last so many)
import os, struct, sys, time

d, want, out = sys.argv[1], int(sys.argv[2]), sys.argv[3]
most = int(sys.argv[4]) if len(sys.argv) > 4 else 400
since = time.time() - float(sys.argv[5]) * 3600 if len(sys.argv) > 5 else 0
COLS, CELL = 25, want + 4


def byte(v):
    return max(0, min(255, int(v * 255 + 0.5))) if v == v else 255


icons = []
for n in os.listdir(d):
    p = os.path.join(d, n)
    if (n.endswith(".isdata") and os.path.getmtime(p) >= since and
            os.path.getsize(p) == want * want * 8 + 48):
        icons.append((os.path.getmtime(p), p))
icons.sort()
print(len(icons), "icons of", want)
icons = icons[:most]
rows = (len(icons) + COLS - 1) // COLS
W, H = COLS * CELL, rows * CELL
pic = bytearray(b"\xff" * (W * H * 3))
for i, (t, p) in enumerate(icons):
    r, c = divmod(i, COLS)
    if c == 0:
        print("row %d: %s" % (r, time.strftime("%m-%d %H:%M", time.localtime(t))))
    px = struct.unpack("<%de" % (want * want * 4), open(p, "rb").read()[48:])
    for y in range(want):
        o = ((r * CELL + y) * W + c * CELL) * 3
        for x in range(want):
            a = (y * want + x) * 4
            k = 1 - px[a + 3]
            pic[o:o + 3] = bytes((byte(px[a] + k), byte(px[a + 1] + k),
                                  byte(px[a + 2] + k)))
            o += 3
with open(out, "wb") as f:
    f.write(b"P6 %d %d 255\n" % (W, H) + pic)
