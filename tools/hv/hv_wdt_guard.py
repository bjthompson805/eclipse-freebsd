# run_guest.py -m script: keep the guest (e.g. its own m1n1, which calls wdt_disable()) from
# disarming the hardware watchdog that hvtest.sh armed, so a hung hypervisor still reboots the Mac.
# Kicks (COUNT = 0) pass through. FreeBSD's explicit reboot sequence also
# passes through once the guest has written all three registers.
# Hooks must never raise: a raising tracer makes the HV retry it forever (shellwrap).
from m1n1.utils import irange
from m1n1.hv import TraceMode

WDT_BLOCK = 0x3882b0000  # /arm-io/wdt and its auxiliary registers (all within 64K)

def _wdt_read(addr, width, **kw):
    try:
        return hv.p.read32(addr) if width <= 32 else hv.p.read64(addr)
    except Exception:
        return 0

WDT_COUNT = WDT_BLOCK + 0x10
WDT_ALARM = WDT_BLOCK + 0x14
WDT_CTL = WDT_BLOCK + 0x1c
REBOOT_SEQUENCE = ((WDT_CTL, 4), (WDT_ALARM, 1), (WDT_COUNT, 0))
reboot_step = 0

def _wdt_write(addr, data, width, **kw):
    global reboot_step
    try:
        write = (addr, data)
        if width == 32 and write == REBOOT_SEQUENCE[reboot_step]:
            reboot_step += 1
            if reboot_step == len(REBOOT_SEQUENCE):
                reboot_step = 0
                hv.log("WDT guard: forwarding guest reboot")
                hv.p.write32(WDT_ALARM, 1)
                hv.p.write32(WDT_COUNT, 0)
                hv.p.write32(WDT_CTL, 4)
            return
        reboot_step = 0
        # Let a kick through (count restart; the guest's apple_wdog keepalive), drop the rest.
        if addr == WDT_COUNT and data == 0:
            hv.p.write32(addr, 0)
            return
        hv.log(f"WDT guard: dropped guest write {addr:#x} = {data:#x}")
    except Exception:
        pass

hv.add_tracer(irange(WDT_BLOCK, 0x10000), "WDT_GUARD", TraceMode.HOOK, read=_wdt_read, write=_wdt_write)
print("WDT guard installed", flush=True)
