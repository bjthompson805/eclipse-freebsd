#!/usr/bin/env python3
"""corners.py OUT.ppm X0 Y0 X1 Y1 PICTURE.ppm... [-s SIZE]

Enlarges the four corners of a window, one row for each picture: the
window's edges are given in the pictures' pixels. Each corner is stretched
to its own darkest and lightest values, so that faint lines show. Also
prints how many pixels of each corner differ from the last picture's.
"""
import argparse
import numpy as np


def read(name):
    with open(name, 'rb') as f:
        data = f.read()
    magic, size, _, pixels = data.split(b'\n', 3)
    assert magic == b'P6', name
    w, h = map(int, size.split())
    return np.frombuffer(pixels, np.uint8, w * h * 3).reshape(h, w, 3)


def main():
    p = argparse.ArgumentParser()
    p.add_argument('out')
    p.add_argument('box', type=int, nargs=4)
    p.add_argument('pictures', nargs='+')
    p.add_argument('-s', type=int, default=64)
    a = p.parse_args()
    x0, y0, x1, y1 = a.box
    s, m = a.s, a.s // 4
    at = [(x0 - m, y0 - m), (x1 + m - s, y0 - m),
          (x0 - m, y1 + m - s), (x1 + m - s, y1 + m - s)]
    sets = []
    for name in a.pictures:
        pic = read(name)
        sets.append([pic[y:y + s, x:x + s].astype(float) for x, y in at])
    rows = []
    for name, corners in zip(a.pictures, sets):
        differ = [int((np.abs(c - l).max(axis=2) > 2).sum())
                  for c, l in zip(corners, sets[-1])]
        print(name.rsplit('/', 1)[-1], 'differs from the last in', differ)
        row = []
        for c in corners:
            low, high = c.min(), c.max()
            c = (c - low) * 255 / max(high - low, 1)
            c = c.astype(np.uint8).repeat(6, 0).repeat(6, 1)
            row.append(np.pad(c, ((3, 3), (3, 3), (0, 0))))
        rows.append(np.concatenate(row, 1))
    out = np.concatenate(rows, 0)
    with open(a.out, 'wb') as f:
        f.write(b'P6\n%d %d\n255\n' % (out.shape[1], out.shape[0]))
        f.write(out.tobytes())


main()
