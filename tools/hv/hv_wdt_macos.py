# run_guest.py -m script for macOS guests: the guest owns the primary watchdog, but its alarm is
# stretched to the maximum (~178 s) so a slow, traced HV boot isn't reset between kicks; the
# auxiliary watchdog channels it enables (0x3882b4100 + 0x20*n) are dropped.
# MACOS_WDT_TRACE=1 logs forwarded writes. MACOS_WDT_STRETCH=1 extends XNU's
# additional 5 s and 10 s thresholds to at least 60 s for comparison runs.
# MACOS_RECOVERY_SECS gives the host exclusive ownership of the reset watchdog.
# Hooks must never raise.
import os

from m1n1.utils import irange
from m1n1.hv import TraceMode

WDT_BLOCK = 0x3882b0000
WDT_COUNT = WDT_BLOCK + 0x10
WDT_ALARM = WDT_BLOCK + 0x14
WDT_CTL = WDT_BLOCK + 0x1c
WDT_HZ = 24_000_000
XNU_ALARMS = (WDT_BLOCK + 0x08, WDT_BLOCK + 0x28)
MIN_XNU_ALARM = 60 * WDT_HZ
TRACE_WDT = os.environ.get("MACOS_WDT_TRACE") == "1"
STRETCH_XNU_ALARMS = os.environ.get("MACOS_WDT_STRETCH") == "1"
RECOVERY_SECS = int(os.environ.get("MACOS_RECOVERY_SECS") or "0")

def _rd(addr, width, **kw):
    try:
        return hv.p.read32(addr) if width <= 32 else hv.p.read64(addr)
    except Exception:
        return 0

def _wr(addr, data, width, **kw):
    try:
        if RECOVERY_SECS and addr < WDT_CTL + 4 and addr + width // 8 > WDT_COUNT:
            if TRACE_WDT:
                hv.log(f"WDT: dropped guest write to host watchdog at {addr:#x}")
            return
        off = addr - WDT_BLOCK
        if off >= 0x4000 and off < 0x8000:
            hv.log(f"WDT: dropped aux {addr:#x} = {data:#x}")
            return
        requested = data
        if addr == WDT_ALARM:
            data = 0xffffffff
        elif STRETCH_XNU_ALARMS and addr in XNU_ALARMS:
            data = max(data, MIN_XNU_ALARM)
        if TRACE_WDT:
            hv.log(f"WDT: write {addr:#x}/{width} requested {requested:#x}, forwarding {data:#x}")
        hv.p.write32(addr, data)
    except Exception:
        pass

hv.add_tracer(irange(WDT_BLOCK, 0x10000), "WDT_MACOS", TraceMode.HOOK, read=_rd, write=_wr)
if RECOVERY_SECS:
    ticks = RECOVERY_SECS * WDT_HZ
    if not 0 < ticks < 2**32:
        raise ValueError("MACOS_RECOVERY_SECS must be between 1 and 178")
    hv.p.write32(WDT_ALARM, ticks)
    hv.p.write32(WDT_COUNT, 0)
    hv.p.write32(WDT_CTL, 4)
    print(f"WDT host recovery armed for {RECOVERY_SECS} s", flush=True)
print("WDT macOS policy installed", flush=True)
