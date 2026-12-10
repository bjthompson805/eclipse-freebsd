# m1n1 HV script: J815 macOS Centauri beta (Bluetooth, fn2) IPC after its handshake.
# Beta BAR 0xb82000000: context at +0x4/+0x8, ring doorbells at +0x1000 + 4 * ring.
# Doorbell 0 is the message ring (ring creation); print each new message, and
# for every created ring print the 16-byte-aligned chunks that changed.
import struct

from m1n1.hw.dart import DART
from m1n1.hv import TraceMode
from m1n1.utils import irange

BAR = 0xb82000000
state = {"dart": None, "ctx": None, "rings": {}, "seen": {}, "n": 0}


def dart():
    if state["dart"] is None:
        state["dart"] = DART.from_adt(u, "/arm-io/dart-apcie0")
    return state["dart"]


def ioread(iova, size):
    dart().invalidate_cache()
    for sid in (3, 1, 2):
        try:
            return dart().ioread(sid, iova, size)
        except Exception:
            pass
    return None


def hexlines(tag, data, base=0):
    for off in range(0, len(data), 32):
        chunk = data[off:off + 32]
        if any(chunk):
            print(f"[n1bt] {tag} +{base + off:#06x}: {chunk.hex(' ')}")


def handshake(event):
    if event.data != 2:
        return
    try:
        iova = hv.p.read32(BAR + 4) | (hv.p.read32(BAR + 8) << 32)
        hdr = ioread(iova, 0x400)
        state["ctx"] = (iova, hdr)
        print(f"[n1bt] beta context {iova:#x}")
        hexlines("ctx", hdr)
    except Exception as error:
        print(f"[n1bt] handshake failed: {error}")


def diff(tag, iova, size):
    data = ioread(iova, size)
    if data is None:
        print(f"[n1bt] {tag} {iova:#x}: unmapped")
        return
    old = state["seen"].get(tag, bytes(size))
    for off in range(0, size, 16):
        if data[off:off + 16] != old[off:off + 16]:
            print(f"[n1bt] {tag} +{off:#06x}: {data[off:off + 16].hex(' ')}")
    state["seen"][tag] = data


def doorbell(event):
    try:
        ring = (event.addr - BAR - 0x1000) // 4
        state["n"] += 1
        print(f"[n1bt] db ring {ring} = {event.data:#x} (#{state['n']})")
        if state["ctx"] is None or state["n"] > 4000:
            return
        iova, hdr = state["ctx"]
        print(f"[n1bt] indices {ioread(iova + 0x78, 0x60).hex(' ')}")
        mcr, mtr = struct.unpack_from("<QQ", hdr, 0x34)
        diff("mtr", mtr, 0x100)
        diff("mcr", mcr, 0x100)
        ents = ioread(mtr, 0x100) or b""
        for slot in range(16):
            h, addr = struct.unpack_from("<IQ", ents, 16 * slot)
            if not addr:
                continue
            msg = ioread(addr, 0x80)
            if msg is None or state["seen"].get(("m", slot)) == msg:
                continue
            state["seen"][("m", slot)] = msg
            print(f"[n1bt] msg[{slot}] hdr {h:#x} addr {addr:#x}")
            hexlines(f"msg[{slot}]", msg)
            if msg[0] == 1:
                rid = struct.unpack_from("<H", msg, 4)[0]
                base = struct.unpack_from("<Q", msg, 8)[0]
                cnt, _, _, esz = struct.unpack_from("<HHHH", msg, 0x18)
                # in-place entries: 16 bytes + footer (260 HCI, 2592 ACL)
                ent = 0xa30 if rid in (2, 8) else 0x114
                state["rings"][rid] = (base, cnt * ent)
                print(f"[n1bt] ring {rid} base {base:#x} count {cnt} esize {esz:#x}")
        for rid, (base, size) in sorted(state["rings"].items()):
            if rid in (1, 2, 7, 8):
                diff(f"r{rid}", base, min(size, 0x8000))
    except Exception as error:
        print(f"[n1bt] doorbell dump failed: {error}")


hv.add_tracer(irange(BAR + 0x107c, 4), "N1_BT_HS", TraceMode.WSYNC, write=handshake)
hv.add_tracer(irange(BAR + 0x1000, 0x40), "N1_BT_DB", TraceMode.WSYNC, write=doorbell)
print("[n1bt] armed")
