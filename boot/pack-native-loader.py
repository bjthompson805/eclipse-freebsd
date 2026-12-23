#!/usr/bin/env python3
"""Fit an existing appended boot payload into the packed m1n1 build's BSS."""

import argparse
from pathlib import Path
import struct
import subprocess


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("elf", type=Path, help="packed m1n1 build's m1n1-raw.elf")
    parser.add_argument("binary", type=Path, help="packed m1n1 build's m1n1.bin")
    parser.add_argument("appended_image", type=Path, help="existing combined raw boot image")
    parser.add_argument("output", type=Path)
    args = parser.parse_args()

    names = {"_start", "_bss_start", "_bss_end", "_payload_start"}
    symbols = {}
    for line in subprocess.check_output(["llvm-nm", str(args.elf)], text=True).splitlines():
        fields = line.split()
        if len(fields) == 3 and fields[-1] in names:
            symbols[fields[-1]] = int(fields[0], 16)
    if names - symbols.keys():
        parser.error("raw ELF is missing required linker symbols")

    image = bytearray(args.binary.read_bytes())
    bss_start = symbols["_bss_start"]
    bss_end = symbols["_bss_end"]
    payload_start = symbols["_payload_start"]
    if symbols["_start"] != 2048 or not (0 < bss_start < bss_end <= payload_start == len(image)):
        parser.error("unexpected raw m1n1 image layout")
    payload = args.appended_image.read_bytes()[payload_start:]
    if not payload or len(payload) + 12 > bss_end - bss_start:
        parser.error("appended image payload is missing or does not fit")
    record = struct.pack("<8sI", b"m1n1bss!", len(payload)) + payload
    end = bss_start + len(record)
    if any(image[bss_start:end]):
        parser.error("packed payload would overwrite nonzero bytes")
    image[bss_start:end] = record
    args.output.write_bytes(image)


if __name__ == "__main__":
    main()
