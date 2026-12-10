# run_guest.py -m: log guest writes to ADT power-state registers.
# PMGR_TRACE_FULL=1 includes the full PMGR windows for unknown registers.
import os

from m1n1.utils import irange
from m1n1.hv import TraceMode

dt = u.adt
if os.environ.get("PMGR_TRACE_FULL") == "1":
    node = dt["/arm-io/pmgr"]
    for index in range(len(node.reg)):
        base, size = node.get_reg(index)
        print(f"[pmgrtrace] pmgr[{index}] {base:#x}+{size:#x}")
        hv.trace_range(irange(base, size), mode=TraceMode.ASYNC, read=False, write=True)
else:
    # The HV's reserved UART and USB hooks continue to log their own writes.
    node = dt[dt._pmgr_path]
    domains = {}
    for device in node.devices:
        if not device.flags.no_ps:
            domains.setdefault(dt.pmgr_dev_get_addr(device), []).append(device.name)
    for addr, names in sorted(domains.items()):
        hv.trace_range(irange(addr, 4), mode=TraceMode.ASYNC, read=False,
                       write=True, name="/".join(names))
    print(f"[pmgrtrace] tracing {len(domains)} power-state registers")
