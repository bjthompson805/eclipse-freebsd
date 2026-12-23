#!/usr/bin/env python3
# Attach an IMG4 manifest (im4m) to an rkosftab: append it (16-aligned) and set the header's
# ticket offset/length words at 0x10/0x14. Usage: ftab_ticket.py <ftab> <im4m> <out>
import struct, sys
ftab, tkt = bytearray(open(sys.argv[1], "rb").read()), open(sys.argv[2], "rb").read()
assert ftab[0x20:0x28] == b"rkosftab" and ftab[0x10:0x18] == bytes(8), "not an unticketed ftab"
off = (len(ftab) + 15) & ~15
ftab += bytes(off - len(ftab)) + tkt
struct.pack_into("<II", ftab, 0x10, off, len(tkt))
open(sys.argv[3], "wb").write(ftab)
print(f"ticket {len(tkt)} bytes at {off:#x}")
