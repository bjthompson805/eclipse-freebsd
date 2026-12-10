#!/usr/bin/env python3
# Build the N1 (Centauri) boot image the way macOS's centaurid does for a normal boot (26.4 log +
# CentauriBooter / AppleConvergedFirmwareUpdater / Centauri*PatchBay code, fw/macos26):
#   - the IMG4 manifest stitched in after the entry table ("setManifestToTopOnData"),
#     header 0x10/0x14 = manifest offset/size;
#   - "nvrm": RTKit NVRAM with only the overrides (wsku = "X0");
#   - "_cal": the radio calibration from the unit's FDR blob BWC3-<N1 ECID> (W2CS, WFCS, BTCS);
#   - "_apb": Alpha (Wi-Fi) patch bay, the TVPM settings from the "centauri" registry node;
#   - "_bpb": Beta (Bluetooth) patch bay.
# New files are appended (data at the end, entries at the end of the table), as ACFUFTABFile does.
# For this Mac (J815) the result is 34134834 bytes, the size centaurid sent.
# Usage: n1_image.py <ftab> <im4m> <BWC3 file> <out>
import struct, sys, zlib

def der(b, i):
    tag = b[i]; i += 1
    if tag & 0x1f == 0x1f:
        while b[i] & 0x80:
            i += 1
        i += 1
    n = b[i]; i += 1
    if n & 0x80:
        k = n & 0x7f; n = int.from_bytes(b[i:i + k], "big"); i += k
    return tag, i, n

def bwc3_subccs(blob):
    """{fourcc: data} from IMG4 { IM4P { "BWC3", ver, OCTET { SEQ { id, ver, [SUBC] SET { SEQ { id, ".", data } } } } } }"""
    _, i, _ = der(blob, 0)                    # IMG4 SEQUENCE
    _, j, n = der(blob, i); i = j + n         # "IMG4"
    _, i, _ = der(blob, i)                    # IM4P SEQUENCE
    for _ in range(3):                        # "IM4P", "BWC3", "1.0"
        _, j, n = der(blob, i); i = j + n
    _, i, _ = der(blob, i)                    # OCTET STRING payload
    _, i, end = der(blob, i); end += i        # SEQUENCE
    out = {}
    while i < end:
        tag, j, n = der(blob, i)
        if tag & 0x1f == 0x1f:                # private tag holding the subCC SET
            _, k, m = der(blob, j)
            k_end = k + m
            while k < k_end:
                _, q, qn = der(blob, k)
                _, r, rn = der(blob, q); cc = blob[r:r + rn][::-1].decode()
                r += rn
                _, r2, r2n = der(blob, r); r = r2 + r2n
                _, s, sn = der(blob, r)
                out[cc] = blob[s:s + sn]
                k = q + qn
            if out:
                break
        i = j + n
    return out

def nvrm(items):
    """RTKit NVRAM ("SvvN"): 0x18-byte header, then {name[8], len, type, data} items."""
    body = b""
    for name, value in items:
        if isinstance(value, str):
            data, kind = value.encode(), 0x20000
        elif isinstance(value, bytes):
            data, kind = value, 0x40000
        else:
            data, kind = struct.pack("<i", value), 0x10000
        body += name.encode().ljust(8, b"\0")[:8] + struct.pack("<II", len(data), kind) + data
    total = 0x18 + len(body)
    return struct.pack("<IIIIII", 0x4e767653, zlib.crc32(body), total, total, 1, 1) + body

def cal(blobs):
    """_cal: 64-byte header (count), 64-byte descriptors (offset at +8, length at +0xc), data."""
    head = struct.pack("<I", len(blobs)).ljust(0x40, b"\0")
    off, descs, data = 0x40 + 0x40 * len(blobs), b"", b""
    for b in blobs:
        descs += (bytes(8) + struct.pack("<II", off, len(b))).ljust(0x40, b"\0")
        data += b
        off += len(b)
    return head + descs + data

def apb(bo2g_thr, bo2g_tab, bo5g_thr, bo5g_tab, dc_thr, dc_tab, volt_lo, volt_hi):
    rec = bytearray(0x1d)
    rec[0:6], rec[6] = bytes(bo2g_tab), bo2g_thr
    rec[7:13], rec[13] = bytes(bo5g_tab), bo5g_thr
    rec[14:20], rec[20] = bytes(dc_tab), dc_thr
    rec[21:25], rec[25:29] = struct.pack("<f", volt_lo), struct.pack("<f", volt_hi)
    return (b"\x01\x1f" + bytes(rec) + b"\xff\x02").ljust(512, b"\0")

def bpb(platform):
    b = bytearray(200)
    struct.pack_into("<II", b, 0, 0xcafecafe, 1)
    b[8:8 + len(platform)] = platform.encode()
    struct.pack_into("<I", b, 0xc4, 0xcafecafe)
    return bytes(b)

def build(ftab, manifest, files):
    assert ftab[0x20:0x28] == b"rkosftab" and ftab[0x10:0x18] == bytes(8)
    n = struct.unpack_from("<I", ftab, 0x28)[0]
    ents = [struct.unpack_from("<4sIII", ftab, 0x30 + 16 * i) for i in range(n)]
    total = n + len(files)
    top = 0x30 + 16 * total
    shift = top + len(manifest) - (0x30 + 16 * n)
    body = bytearray(ftab[0x30 + 16 * n:])
    table = b"".join(struct.pack("<4sIII", t, o + shift, l, p) for t, o, l, p in ents)
    end = top + len(manifest) + len(body)
    for tag, data in files:
        table += struct.pack("<4sIII", tag.encode(), end, len(data), 0)
        body += data
        end += len(data)
    hdr = bytearray(ftab[:0x30])
    struct.pack_into("<II", hdr, 0x10, top, len(manifest))
    struct.pack_into("<I", hdr, 0x28, total)
    return bytes(hdr) + table + manifest + bytes(body)

if __name__ == "__main__":
    ftab = open(sys.argv[1], "rb").read()
    im4m = open(sys.argv[2], "rb").read()
    sub = bwc3_subccs(open(sys.argv[3], "rb").read())
    files = [
        ("nvrm", nvrm([("wsku", "X0")])),
        ("_cal", cal([sub["W2CS"], sub["WFCS"], sub["BTCS"]])),
        # J815 "centauri" node: thresholds 65/65/85, tables, 2.9 V / 3.3 V
        ("_apb", apb(65, [0, 1, 0, 1, 0, 1], 65, [0, 1, 0, 1, 0, 1], 85,
                     [100, 50, 100, 50, 100, 50], 2.9, 3.3)),
        ("_bpb", bpb("J815AP")),
    ]
    img = build(ftab, im4m, files)
    open(sys.argv[4], "wb").write(img)
    print(f"{len(img)} bytes; " + ", ".join(f"{t} {len(d)}" for t, d in files))
