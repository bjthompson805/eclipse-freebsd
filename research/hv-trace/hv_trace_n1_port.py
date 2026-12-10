# m1n1 HV script: trace the J815 N1 apcie port, lane and PERST# pad registers
# that n1_port_cycle() touches, skipping the RID2SID/MSI map tables.
from m1n1.utils import irange
from m1n1.hv import TraceMode

for base, size in ((0x488028000, 0x3000), (0x48f010000, 0x4000), (0x39a000300, 4)):
    print(f"[n1port] tracing {base:#x}+{size:#x}")
    hv.trace_range(irange(base, size), mode=TraceMode.ASYNC)
