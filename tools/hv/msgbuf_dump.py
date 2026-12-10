#!/usr/bin/env python3
# Read a FreeBSD kernel message buffer out of RAM through the m1n1 proxy, e.g.
# right after a reset, while the stub's m1n1 waits in its proxy window.
# Usage: msgbuf_dump.py HDR_PA BUF_PA SIZE OUT   (proxyclient on PYTHONPATH, M1N1DEVICE set)
import struct, sys
from m1n1.setup import *

hdr_pa, buf_pa, size = (int(a, 0) for a in sys.argv[1:4])
hdr = iface.readmem(hdr_pa, 40)
ptr, magic, msize, wseq, rseq = struct.unpack("<QIIII", hdr[:24])
buf = iface.readmem(buf_pa, size)
print(f"magic {magic:#x} (want 0x63062) size {msize} wseq {wseq} ptr {ptr:#x}")
# msg_wseq counts modulo seqmod (a multiple of size): the oldest byte is at wseq % size.
w = wseq % size
text = buf[w:] + buf[:w]
open(sys.argv[4], "wb").write(text)
print(text.replace(b"\0", b"").decode(errors="replace")[-3000:])
