# m1n1 HV script (run_guest.py -m): trace N1 PCIe config, BAR, DART and GPIO accesses.
# N1_TRACE_ENDPOINT_ONLY=1 captures config and BAR accesses without the port setup traffic.
import os

from m1n1.utils import irange
from m1n1.hv import TraceMode

endpoint_only = os.environ.get("N1_TRACE_ENDPOINT_ONLY") == "1"

def trace_node(path, idx=None, mode=TraceMode.ASYNC):
    node = u.adt[path]
    regs = range(len(node.reg)) if idx is None else idx
    for i in regs:
        base, size = node.get_reg(i)
        print(f"[n1trace] {path}[{i}] {base:#x}+{size:#x}")
        hv.trace_range(irange(base, size), mode=mode)

trace_node("/arm-io/apcie", idx=(0,) if endpoint_only else None)
if not endpoint_only:
    trace_node("/arm-io/dart-apcie0")
# BAR windows of the N1 (apcie ranges, parent side)
for r in u.adt["/arm-io/apcie"].ranges:
    print(f"[n1trace] apcie range {r.parent_addr:#x}+{r.size:#x}")
    hv.trace_range(irange(r.parent_addr, r.size), mode=TraceMode.ASYNC)
# aop-gpio (centauri error_detect pin 0x2d) and the main GPIO block (PERST#/CLKREQ)
if not endpoint_only:
    for g in ("/arm-io/aop-gpio", "/arm-io/gpio0"):
        try:
            trace_node(g)
        except Exception as e:
            print(f"[n1trace] {g}: {e}")
print("[n1trace] armed")
