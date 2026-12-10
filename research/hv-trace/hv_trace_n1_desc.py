# Optional run_guest.py script for the J815 macOS BAR layout.
# Read the scatter table through the live DART just before each boot doorbell.
# N1_CAPTURE_FTAB optionally saves the secondary image to a new local file.
import os
import struct
from pathlib import Path

from m1n1.hw.dart import DART
from m1n1.hv import TraceMode
from m1n1.utils import irange

capture_path = os.environ.get("N1_CAPTURE_FTAB")


def snapshot_descriptor(event, bar):
    try:
        lo, hi, size = (hv.p.read32(bar + off) for off in (0x8044, 0x8048, 0x804c))
        iova = (hi << 32) | lo
        print(f"[n1desc] doorbell {event.addr:#x} = {event.data:#x}, descriptor {iova:#x}+{size:#x}")
        if not iova or size != 0x20:
            return

        # XNU powers the DART during PCIe bring-up. Avoid reading it at script load.
        dart = DART.from_adt(u, "/arm-io/dart-apcie0")
        for sid in (1, 0, 17):
            try:
                data = dart.ioread(sid, iova, size)
            except Exception as error:
                print(f"[n1desc] SID {sid}: {error}")
                continue
            image, length, flags = struct.unpack_from("<QII", data)
            print(f"[n1desc] SID {sid}: {data.hex(' ')}")
            print(f"[n1desc] image={image:#x} length={length:#x} flags={flags:#x}")
            header = dart.ioread(sid, image, min(length, 0x30))
            print(f"[n1desc] image header: {header.hex(' ')}")
            if capture_path and event.addr - bar == 0x9070:
                if not 0x30 <= length <= 64 * 1024 * 1024 or header[0x20:0x28] != b"rkosftab":
                    print("[n1desc] secondary payload is not a supported FTAB")
                    return
                payload = dart.ioread(sid, image, length)
                with Path(capture_path).open("xb") as output:
                    output.write(payload)
                print(f"[n1desc] saved {len(payload):#x} bytes to {capture_path}")
            if event.addr - bar == 0x9070:
                snapshot_memswap(dart, sid)
            return
    except Exception as error:
        print(f"[n1desc] snapshot failed: {error}")


def snapshot_memswap(dart, sid):
    # Compare the memswap buffer (config 0xf88/0xf8c/0xf90) with FreeBSD.
    try:
        for fn in range(3):
            cfg = 0x1cb0100000 + (fn << 12)
            vid = hv.p.read32(cfg)
            if vid == 0xffffffff:
                continue
            lo, hi, size = (hv.p.read32(cfg + off) for off in (0xf88, 0xf8c, 0xf90))
            print(f"[n1mswp] fn{fn} id={vid:#x} memswap={(hi << 32) | lo:#x}+{size:#x}")
            if not (lo or hi) or not size:
                continue
            base = (hi << 32) | lo
            print(f"[n1mswp] seed: {dart.ioread(sid, base, 0x40).hex(' ')}")
            for off in (0x200000, 0x200300):
                print(f"[n1mswp] +{off:#x}: {dart.ioread(sid, base + off, 0x100).hex(' ')}")
            mapped = [(hex(a) if a is not None else None, hex(l))
                      for a, l in dart.iotranslate(sid, base, size)]
            print(f"[n1mswp] {len(mapped)} runs: {mapped[:32]}")
        dart.dump_device(sid)
    except Exception as error:
        print(f"[n1mswp] snapshot failed: {error}")


for bar, doorbell in ((0xb82000000, 0x9000), (0xb82020000, 0x9070)):
    hv.add_tracer(irange(bar + doorbell, 4), "N1_DESCRIPTOR", TraceMode.WSYNC,
                  write=snapshot_descriptor, bar=bar)
