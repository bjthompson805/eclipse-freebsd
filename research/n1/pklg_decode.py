#!/usr/bin/env python3
# Decode an Apple PacketLogger .pklg into one line per packet: type, opcode/event, hex.
import struct
import sys

TYPES = {0: "CMD", 1: "EVT", 2: "ACLtx", 3: "ACLrx", 8: "SCOtx", 9: "SCOrx", 0xfb: "NOTE", 0xfc: "NOTE", 0xfd: "NOTE"}
d = open(sys.argv[1], "rb").read()
o = n = 0
while o + 13 <= len(d):
    ln, ts = struct.unpack_from(">IQ", d, o)
    typ = d[o + 12]
    body = d[o + 13:o + 4 + ln]
    o += 4 + ln
    n += 1
    t = TYPES.get(typ, f"t{typ:02x}")
    if typ == 0 and len(body) >= 3:
        op = body[0] | body[1] << 8
        info = f"op {op:04x} ogf {op >> 10:02x} ocf {op & 0x3ff:03x}"
    elif typ == 1 and len(body) >= 2:
        info = f"ev {body[0]:02x}"
        if body[0] == 0x0e:
            info += f" cc {body[3] | body[4] << 8:04x} st {body[5]:02x}" if len(body) > 5 else ""
        elif body[0] == 0x0f:
            info += f" cs st {body[2]:02x} op {body[4] | body[5] << 8:04x}"
        elif body[0] == 0x3e:
            info += f" le {body[2]:02x}"
    elif typ >= 0xfb:
        info = body.decode(errors="replace").strip("\0")
        print(f"{n:5d} {ts >> 32}.{ts & 0xffffffff:06d} {t} {info}")
        continue
    else:
        info = ""
    print(f"{n:5d} {ts >> 32}.{ts & 0xffffffff:06d} {t:5s} {info:28s} {body[:48].hex(' ')}")
