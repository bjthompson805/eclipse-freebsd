import os
# m1n1 HV script: J815 macOS Centauri IPC setup after the secondary boot.
# Dump each context header at its handshake and the control rings at doorbells.
import re
import struct

from m1n1.hw.dart import DART
from m1n1.hv import TraceMode
from m1n1.utils import irange

# (control register, address registers) per function BAR
HANDSHAKES = {
    0xb8200107c: (0xb82000004, 0xb8200000c),
    0xb82011028: (0xb82010010, 0xb82010018),
    0xb8202907c: (0xb82028054, None),
}
state = {"dart": None, "ctx": {}, "rings": 0}
lo = hi = 0


def dart():
    if state["dart"] is None:
        state["dart"] = DART.from_adt(u, "/arm-io/dart-apcie0")
    return state["dart"]


def ioread(iova, size, sids=(1, 2, 3)):
    # macOS re-creates rings at the same IOVA on new pages: drop cached PTEs
    dart().invalidate_cache()
    for sid in sids:
        try:
            return sid, dart().ioread(sid, iova, size)
        except Exception:
            pass
    return None, None


def dump(tag, iova, size):
    sid, data = ioread(iova, size)
    if data is None:
        print(f"[n1ipc] {tag} {iova:#x}: unmapped")
        return None
    for off in range(0, size, 32):
        print(f"[n1ipc] {tag} sid{sid} +{off:#05x}: {data[off:off + 32].hex(' ')}")
    return data


def dump_rx():
    # Control receive buffers (ring 2, SID 1): strings and record tails.
    base = state.get("bases", {}).get(2)
    if not base:
        print("[n1rx] ring 2 unknown")
        return
    dart().invalidate_cache()
    ring = dart().ioread(1, base, 0x100)
    for e in range(16):
        hdr, addr, idx = struct.unpack_from("<IQI", ring, 16 * e)
        if not ring[16 * e + 15]:
            continue
        length = min(hdr >> 8, 0x8000)
        data = dart().ioread(1, addr, max(length, 0x10) + 0x10 & ~0xf)[:length]
        key = (addr, length, hash(data))
        if key in state.setdefault("rxseen", set()):
            continue
        state["rxseen"].add(key)
        print(f"[n1rx] buf {e} type {hdr & 0xff} len {length:#x}")
        if length <= 0x40:
            print(f"[n1rx]   {data.hex(' ')}")
            continue
        for run in re.findall(rb"[ -~]{4,}", data):
            print(f"[n1rx]   s {run.decode()}")
        for off in range(0, length, 32):
            print(f"[n1rx]   +{off:#06x}: {data[off:off + 32].hex(' ')}")


def bar_status(tag):
    if os.environ.get("N1_BAR_STATUS") != "1":
        return
    # BAR +0x900..0x93c of alpha (fn1) and beta (fn2); FreeBSD reads 0x8 / 0x7f at +0x920
    for fn, bar in ((1, 0xb82010000), (2, 0xb82000000)):
        w = " ".join(f"{hv.p.read32(bar + 0x900 + 4 * k):08x}" for k in range(16))
        print(f"[n1ipc] {tag} fn{fn} bar+0x900: {w}")

DART_DUMPED = set()

def dart_status(tag):
    # PCIe DART (t8110 layout): stream enables 0xc00, TCR 0x1000+4*sid, TTBR 0x1400+4*sid
    if os.environ.get("N1_DART") != "1" or tag in DART_DUMPED:
        return
    DART_DUMPED.add(tag)
    base = 0x488000000
    en = " ".join(f"{hv.p.read32(base + 0xc00 + 4 * k):08x}" for k in range(8))
    print(f"[n1dart] {tag} enable {en}")
    rid = " ".join(f"{hv.p.read32(0x48802b000 + 4 * k):08x}" for k in range(16))
    print(f"[n1dart] {tag} rid2sid {rid}")
    for sid in range(32):
        tcr = hv.p.read32(base + 0x1000 + 4 * sid)
        ttbr = hv.p.read32(base + 0x1400 + 4 * sid)
        if tcr or ttbr:
            print(f"[n1dart] {tag} sid {sid}: TCR {tcr:#x} TTBR {ttbr:#x}")

def dart_walk(sid):
    # print raw nonzero entries of the top table and of each table it points to
    base = 0x488000000
    ttbr = hv.p.read32(base + 0x1400 + 4 * sid)
    l1 = (ttbr >> 2) << 14
    print(f"[n1dart] walk sid {sid} ttbr {ttbr:#x} table {l1:#x}")
    def nz(addr, tag, depth):
        d = hv.iface.readmem(addr, 2048 * 8)
        n = 0
        for i in range(2048):
            e = int.from_bytes(d[8 * i:8 * i + 8], "little")
            if e == 0:
                continue
            n += 1
            if n <= 24:
                print(f"[n1dart] {tag}[{i:#x}] = {e:#x}")
            if depth < 2 and n <= 4:
                nz((e & 0x3ffffffc00) << 4, f"{tag}.{i:#x}", depth + 1)
        print(f"[n1dart] {tag}: {n} nonzero")
    nz(l1, f"sid{sid}", 0)

def alpha_stage(tag):
    # alpha (fn1) exec stage at BAR +0x8; log every change with the event that saw it
    v = hv.p.read32(0xb82010008)
    if state.get("astage") != v:
        state["astage"] = v
        print(f"[n1stage] alpha +0x8 = {v:#x} at {tag}")


def handshake(event, regs):
    alpha_stage(f"handshake {event.addr:#x}={event.data:#x}")
    try:
        if event.addr == 0xb82011028 and event.data == 1 and os.environ.get("N1_DART") == "1":
            dart_walk(17); dart_walk(1)
        if event.addr == 0xb82011028 and event.data == 1:
            dart_status("alpha-hs1")
        bar_status(f"hs {event.addr:#x}={event.data}")
        if event.data != 2:
            return
        addr, extra = regs
        iova = hv.p.read32(addr) | (hv.p.read32(addr + 4) << 32)
        print(f"[n1ipc] handshake {event.addr:#x} context {iova:#x}")
        for fn in range(3):
            cfg = 0x1cb0100000 + (fn << 12)
            print(f"[n1ipc] fn{fn} id {hv.p.read32(cfg):#x} bar0 "
                  f"{hv.p.read32(cfg + 0x10):#x} {hv.p.read32(cfg + 0x14):#x}")
            if event.addr == 0xb82011028:
                for off in range(0, 0x400, 16):
                    w = [hv.p.read32(cfg + off + 4 * k) for k in range(4)]
                    print(f"[n1cfg] fn{fn} {off:#05x}: " + " ".join(f"{x:08x}" for x in w))
        global lo, hi
        if extra:
            lo, hi, word = (hv.p.read32(extra + o) for o in (0, 4, 8))
            print(f"[n1ipc] extra {(hi << 32) | lo:#x} word {word:#x}")
        if event.addr == 0xb82011028:
            dump_rx()
        if event.addr != 0xb8202907c:
            for sid in (2, 3):
                for name, a, n in (("ctx", iova, 0x400), ("extra", (hi << 32) | lo, 0x100)):
                    try:
                        data = dart().ioread(sid, a, n)
                    except Exception as error:
                        print(f"[n1ipc] {name}@{event.addr:#x} sid{sid}: {error}")
                        continue
                    for off in range(0, n, 32):
                        if any(data[off:off + 32]):
                            print(f"[n1ipc] {name}@{event.addr:#x} sid{sid} +{off:#05x}: "
                                  f"{data[off:off + 32].hex(' ')}")
            return
        hdr = dump(f"ctx@{event.addr:#x}", iova, 0x80)
        if hdr:
            state["ctx"][event.addr] = (iova, hdr)
    except Exception as error:
        print(f"[n1ipc] handshake dump failed: {error}")


def dump_ring(tag, ring_iova, seen):
    sid, ring = ioread(ring_iova, 0x100)
    if ring is None:
        return
    for slot in range(16):
        hdr, addr = struct.unpack_from("<IQ", ring, 16 * slot)
        if not addr:
            continue
        sid, msg = ioread(addr, 0x200)
        if msg is None:
            continue
        # ring (re)creation: record the base even if this slot looks unchanged
        if tag == "tr0" and msg[0] == 1:
            state.setdefault("bases", {})[msg[4]] = struct.unpack_from("<Q", msg, 8)[0]
        if seen.get((tag, slot)) == msg:
            continue
        seen[(tag, slot)] = msg
        end = max((i for i, b in enumerate(msg) if b), default=0) + 1
        print(f"[n1ipc] {tag}[{slot}] hdr {hdr:#x} addr {addr:#x}")
        for off in range(0, (end + 31) & ~31, 32):
            print(f"[n1ipc]   +{off:#05x}: {msg[off:off + 32].hex(' ')}")


def doorbell(event):
    alpha_stage(f"doorbell {event.addr:#x}={event.data:#x}")
    try:
        print(f"[n1ipc] control doorbell {event.addr:#x} = {event.data:#x}")
        bar_status(f"db {event.addr:#x}={event.data:#x}")
        dart_status("first-db")
        dump_rx()
        if state["rings"] >= 400 or 0xb8202907c not in state["ctx"]:
            return
        state["rings"] += 1
        base, hdr = state["ctx"][0xb8202907c]
        if state["rings"] == 1:
            dump("ctxfull", base, 0x400)
        sid, ind = ioread(base + 0x78, 0x38)
        print(f"[n1ipc] indices {ind.hex(' ')}")
        mcr, mtr = struct.unpack_from("<QQ", hdr, 0x34)
        seen = state.setdefault("seen", {})
        dump_ring("tr0", mtr, seen)
        ring = (event.addr - 0xb82029000) // 4
        base = state.get("bases", {}).get(ring)
        if ring == 3 and base:
            # host message just posted: always print it (and the next slot)
            slot = (event.data - 1) % 16
            sid, data = ioread(base + 0x40 * slot, 0x80)
            print(f"[n1ipc] ring3 base {base:#x} slot {slot} sid {sid}: "
                  f"{data.hex(' ') if data else 'unreadable'}")
        b3 = state.get("bases", {}).get(3)
        if b3 and ring != 3:
            # late re-read: is a slot that read as zero at its doorbell filled now?
            _, d3 = ioread(b3, 0x400)
            for e in range(16):
                ent = d3[0x40 * e:0x40 * e + 0x40] if d3 else b""
                if any(ent) and seen.get(("r", 3, e)) != ent:
                    seen[("r", 3, e)] = ent
                    print(f"[n1ipc] late ring3[{e}] {ent.hex(' ')}")
        if ring == 3 and base:
            try:
                pa = dart().iotranslate(1, base + 0x40 * slot, 0x40)
                print(f"[n1ipc] ring3 slot {slot} pa {pa}")
            except Exception as error:
                print(f"[n1ipc] ring3 translate failed: {error}")
        if ring and base:
            sid, data = ioread(base, 0x400)
            for e in range(16):
                ent = data[0x40 * e:0x40 * e + 0x40] if data else b""
                if any(ent) and seen.get(("r", ring, e)) != ent:
                    seen[("r", ring, e)] = ent
                    print(f"[n1ipc] ring{ring}[{e}] {ent.hex(' ')}")
    except Exception as error:
        print(f"[n1ipc] doorbell dump failed: {error}")


for reg, regs in HANDSHAKES.items():
    hv.add_tracer(irange(reg, 4), "N1_IPC_HS", TraceMode.WSYNC, write=handshake, regs=regs)
for off in (0x9000, 0x9008, 0x900c, 0x9010):
    hv.add_tracer(irange(0xb82020000 + off, 4), "N1_IPC_DB", TraceMode.WSYNC, write=doorbell)
print("[n1ipc] armed")
