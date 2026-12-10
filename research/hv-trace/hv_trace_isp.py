# m1n1 HV script (run_guest.py -m): trace how macOS brings the M5 (T8142,
# ISP17a) camera ISP up: its coprocessor/GPIO/mailbox window, its PMGR power
# words, dart-isp (with the DAPF) and the exclave indicator's ISP watchdog.
# Writes are synchronous (in order); reads are logged without stalling.
from m1n1.utils import irange
from m1n1.hv import TraceMode

MODE = TraceMode.WSYNC

def trace(name, base, size, read=True):
    print(f"[isptrace] {name} {base:#x}+{size:#x}{'' if read else ' (writes)'}")
    hv.trace_range(irange(base, size), mode=MODE, name=name, read=read)

isp = u.adt["/arm-io/isp"]
coproc, coproc_size = isp.get_reg(0)
pmgr, _ = isp.get_reg(1)		# the main PMGR: only the ISP's words
local, local_size = isp.get_reg(2)

trace("isp", coproc, coproc_size)
# PMGR: writes only. Traced power-state polls (m1n1's 10000 reads of the
# read-only ISP_CPU_CORE1 word) stalled a guest boot.
trace("pmgr-isp-sys", pmgr + 0x2f8, 0x8, read=False)
trace("pmgr-ispsens", pmgr + 0x190, 0x10, read=False)
trace("pmgr-isp17a", pmgr + 0x4000, 0x80, read=False)
trace("pmgr-isp-local", local, local_size, read=False)

dart = u.adt["/arm-io/dart-isp"]
for i in range(len(dart.reg)):
    base, size = dart.get_reg(i)
    trace(f"dart-isp[{i}]", base, size)

# The exclave indicator controller's ISP watchdog (mmio-wd-isp)
for node in u.adt["/arm-io"]:
    try:
        wd = node.mmio_wd_isp
    except AttributeError:
        continue
    trace(f"{node.name}-wd-isp", wd[0], wd[1])

print("[isptrace] armed")
