# m1n1 HV script: trace config-space writes to the N1 functions (ECAM bus 1).
from m1n1.utils import irange
from m1n1.hv import TraceMode

print("[n1cfg] tracing bus 1 functions 0-2")
hv.trace_range(irange(0x1cb0100000, 0x3000), mode=TraceMode.ASYNC, read=False, write=True)
