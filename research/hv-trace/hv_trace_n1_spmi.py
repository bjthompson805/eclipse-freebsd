# m1n1 HV script: raw trace of the AOP SPMI controller (N1 "spmi-wifibt", addr 0x0e)
# and the main PMU SPMI controller, to find N1 power/enable commands outside
# PCIe and SMC. Gen4 layout: status +0x200, command FIFO +0x210, reply +0x220.
from m1n1.utils import irange
from m1n1.hv import TraceMode

for path in ("/arm-io/aop-spmi0", "/arm-io/nub-spmi0"):
    try:
        base, size = u.adt[path].get_reg(0)
        print(f"[n1spmi] tracing {path} {base:#x}+{size:#x}")
        hv.trace_range(irange(base, size), mode=TraceMode.SYNC)
    except Exception as e:
        print(f"[n1spmi] {path}: {e}")
