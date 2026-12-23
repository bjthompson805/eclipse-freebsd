#!/usr/bin/env python3
"""Symbolize addresses from a Darwin process (DTrace ustack() output) with the
image map DYLD_PRINT_SEGMENTS=1 printed for the same run.

usage: symbolize.py <segments-output> <stack-file> [root]

Images are looked up under the root (default the Darling root,
/compat/darling) first;
each address becomes "image function file:line" through llvm-symbolizer19,
using the offset from the image's __TEXT start (dylib __TEXT vmaddr is 0).
"""
import re
import subprocess
import sys


def load_map(path):
    images = []
    image = None
    with open(path, errors="replace") as f:
        for line in f:
            m = re.search(r"dyld: Mapping (\S+)", line)
            if m:
                image = m.group(1)
                continue
            m = re.search(r"__TEXT at (0x[0-9A-Fa-f]+)->(0x[0-9A-Fa-f]+)", line)
            if m and image is not None:
                images.append((int(m.group(1), 16), int(m.group(2), 16), image))
    return images


def symbolize(obj, offset):
    try:
        out = subprocess.run(
            ["llvm-symbolizer19", "--obj=" + obj, "--default-arch=arm64",
             hex(offset)], capture_output=True, text=True, timeout=30).stdout
    except OSError:
        return "?"
    lines = [l for l in out.splitlines() if l]
    return " ".join(lines[:2]) if lines else "?"


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    root = sys.argv[3] if len(sys.argv) > 3 else "/compat/darling"
    images = load_map(sys.argv[1])
    with open(sys.argv[2], errors="replace") as f:
        for line in f:
            m = re.fullmatch(r"\s*(0x[0-9a-f]+)\s*", line)
            if not m:
                print(line.rstrip())
                continue
            addr = int(m.group(1), 16)
            hit = next((i for i in images if i[0] <= addr <= i[1]), None)
            if hit is None:
                print("  %#x ?" % addr)
                continue
            start, _, image = hit
            obj = root + image if not image.startswith(root) else image
            print("  %#x %s +%#x %s" % (addr, image.rsplit("/", 1)[-1],
                                        addr - start, symbolize(obj, addr - start)))


if __name__ == "__main__":
    main()
