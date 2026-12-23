#!/usr/bin/env python3
# Convert a macOS Multitouch.im4p (IPSW Firmware/Jxxx_Multitouch.im4p) to the trackpad
# firmware blob the MTP driver uploads (Asahi's tpmtfw-<machine>.bin: "HIDF" header + CBOR-ish
# serialization of the C1FD* plist). Serializer follows asahi-installer asahi_firmware/multitouch.py.
# Usage: mtfw_convert.py <in.im4p> <out.bin>
import sys, struct, copy, plistlib
import xml.etree.ElementTree as ET

def der(b, p):
    tag = b[p]; l = b[p + 1]; p += 2
    if l & 0x80:
        n = l & 0x7f; l = int.from_bytes(b[p:p + n], "big"); p += n
    return tag, b[p:p + l], p + l

def im4p_payload(b):
    _, seq, _ = der(b, 0)
    p, items = 0, []
    while p < len(seq):
        t, v, p = der(seq, p); items.append(v)
    assert items[0] == b"IM4P", items[0]
    return items[1].decode(), items[3]

def load_plist_xml(x):
    root = ET.fromstring(x)
    ids = {e.get("ID"): e for e in root.iter() if e.get("ID") is not None}
    def fix(e):
        for i, c in enumerate(list(e)):
            if c.get("IDREF") is not None:
                c = copy.deepcopy(ids[c.get("IDREF")]); e[i] = c
            fix(c)
        for a in ("ID", "IDREF", "size"):
            e.attrib.pop(a, None)
    fix(root)
    doc = b'<?xml version="1.0" encoding="UTF-8"?><plist version="1.0">' + ET.tostring(root) + b"</plist>"
    return plistlib.loads(doc)

def plist_to_bin_trackpad(plist):
    iface_offset = None
    for i in plist:
        if i["Type"] == "Config":
            for j in i["Config"]["Interface Config"]:
                if "HIDRecorder Descriptor" in j.keys():
                    continue
                j["bInterfaceNumber"] = None

    def serialize(o):
        if o is None:
            yield None
        elif o is True:
            yield bytes([0xf5])
        elif isinstance(o, dict):
            assert len(o) < 0x10
            yield bytes([0xa0 + len(o)])
            for k, v in o.items():
                yield from serialize(k)
                yield from serialize(v)
        elif isinstance(o, list):
            assert len(o) < 0x18
            yield bytes([0x80 + len(o)])
            for v in o:
                yield from serialize(v)
        elif isinstance(o, str):
            o = o.encode("utf-8") + b"\0"
            if len(o) < 0x18:
                yield bytes([0x60 + len(o)])
            else:
                assert len(o) <= 0xff
                yield bytes([0x78, len(o)])
            yield o
        elif isinstance(o, int):
            if o < 0x18:
                yield bytes([o])
            elif o <= 0xff:
                yield bytes([0x18, o])
            elif o <= 0xffff:
                yield bytes([0x19]); yield struct.pack(">H", o)
            else:
                yield bytes([0x1a]); yield struct.pack(">I", o)
        elif isinstance(o, bytes):
            assert len(o) <= 0xffff
            yield (4, 3)
            yield struct.pack(">BH", 0x59, len(o))
            yield o
        else:
            raise Exception(f"unsupported {type(o)}")

    def add_padding(l):
        nonlocal iface_offset
        off = 0
        for b in l:
            if b is None:
                assert iface_offset is None
                iface_offset = off
                b = b"\x00"
            if isinstance(b, tuple):
                align, i = b
                if (off + i) % align != 0:
                    pad = align - ((off + i) % align)
                    off += pad
                    yield b"\xd3" * pad
            else:
                off += len(b)
                yield b

    blob = b"".join(add_padding(serialize(plist)))
    assert iface_offset is not None
    hdr = struct.pack("<4sIII", b"HIDF", 1, 32, len(blob)) + struct.pack("<I12x", iface_offset)
    return hdr + blob

name, xml = im4p_payload(open(sys.argv[1], "rb").read())
assert name == "mtfw", name
plist = load_plist_xml(xml.rstrip(b"\0"))
keys = [k for k in plist if k.startswith("C1FD")]
print("keys:", list(plist), "-> trackpad", keys)
assert len(keys) == 1
out = plist_to_bin_trackpad(plist[keys[0]])
open(sys.argv[2], "wb").write(out)
print(f"wrote {len(out)} bytes")
