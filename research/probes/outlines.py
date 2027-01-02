#!/usr/bin/env python3
# Looks for wrong outlines of darwin/tests/outlinetest.html in pictures of the
# whole window (binary PPM), taken while it repaints them. macOS's screen is
# scaled to the window, so no two outlines have the same pixels: each pixel is
# compared with its own median over the pictures.
# A fault that is always there doesn't show this way: -m keeps the medians,
# -c compares them with another run's.
# -g: for outlinetest-new.html (see the page): pictures that are mostly alike are one layout,
# and each layout has its own medians (one with under 5 pictures is left out).
# -v: each wrong picture's 16x16 blocks, as x,y:pixels.
# Usage: outlines.py [-g] [-v] [-m MEDIAN.npy] [-c OTHER.npy] [-o BAD.ppm] PICTURE.ppm...
#   -o: the worst place, 8 times as big, and what it should be under it
import getopt
import sys
import numpy as np

opts, args = getopt.getopt(sys.argv[1:], "gvm:c:o:")
opts = dict(opts)
STEP = 16


def read(path):
    d = open(path, "rb").read()
    f = d.split(None, 4)
    w, h = int(f[1]), int(f[2])
    return np.frombuffer(d, np.uint8, w * h * 3, len(d) - w * h * 3).reshape(h, w, 3)


def blocks(bad):
    """the 16x16 blocks with wrong pixels, and how many each has"""
    h, w = (s // STEP * STEP for s in bad.shape)
    n = bad[:h, :w].reshape(h // STEP, STEP, w // STEP, STEP).sum((1, 3))
    return {(int(x) * STEP, int(y) * STEP): int(n[y, x])
            for y, x in zip(*np.nonzero(n))}


def show(path, img, ref, at):
    x, y = max(0, at[0] - 40), max(0, at[1] - 24)
    two = np.concatenate([a[y:y + 64, x:x + 120] for a in (img, ref)])
    two = two.astype(np.uint8).repeat(8, 0).repeat(8, 1)
    with open(path, "wb") as f:
        f.write(b"P6 %d %d 255\n" % (two.shape[1], two.shape[0]) + two.tobytes())


# where the outlines are: the blue between the toolbar and the page's end
first = read(args[-1]).astype(int)
blue = (first[..., 0] < 90) & (abs(first[..., 1] - 125) < 35) & (first[..., 2] > 200)
blue[:150] = False
blue[800:] = False
rows, cols = np.nonzero(blue.sum(1) > 300)[0], np.nonzero(blue.sum(0) > 60)[0]
if len(rows) == 0 or len(cols) == 0:
    sys.exit("no outlines found")
box = np.s_[rows[0] - 4:rows[-1] + 5, cols[0] - 4:cols[-1] + 5]
pics = np.stack([read(a)[box] for a in args])
groups = []
for i, p in enumerate(pics):
    for g in groups if "-g" in opts else groups[:1]:
        if "-g" not in opts or (abs(p[::2, ::2].astype(np.int16) -
                                    pics[g[0]][::2, ::2]).max(2) > 24).sum() < 1500:
            g.append(i)
            break
    else:
        groups.append([i])
if "-g" in opts:
    print("layouts' pictures:", [len(g) for g in groups])
    groups = [g for g in groups if len(g) >= 5]
    if not groups:
        sys.exit("no layout with 5 pictures")
worst, total, hit = (0,), 0, 0
for g in groups:
    med = np.median(pics[g], axis=0).astype(np.int16)
    for i in g:
        b = blocks(abs(pics[i].astype(np.int16) - med).max(2) > 24)
        total += len(b)
        hit += bool(b)
        if b and "-v" in opts:
            print("picture %d (layout of %d): %s" % (i, g[0],
                " ".join("%d,%d:%d" % (*at, n) for at, n in list(b.items())[:24])))
        for at, n in b.items():
            if n > worst[0]:
                worst, ref = (n, i, at), med
if not total:
    ref = med
print("%d pictures of %dx%d: wrong in %d, %d blocks%s" % (
    sum(map(len, groups)), ref.shape[1], ref.shape[0], hit, total,
    "; worst: %d pixels at %s in picture %d" % (worst[0], worst[2], worst[1])
    if total else ""))
if "-o" in opts and total:
    show(opts["-o"], pics[worst[1]], ref, worst[2])
if "-m" in opts:
    np.save(opts["-m"], ref)
if "-c" in opts:
    other = np.load(opts["-c"])
    if other.shape != ref.shape:
        sys.exit("the other run's outlines are at another place")
    b = blocks(abs(other - ref).max(2) > 24)
    print("against the other run: %d blocks differ %s" % (len(b), list(b.items())[:5]))
