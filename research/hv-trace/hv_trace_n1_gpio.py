# m1n1 HV script: trace the GPIO blocks (WLAN/BT enables) alongside the N1 IPC hooks.
from m1n1.utils import irange
from m1n1.hv import TraceMode

for path in ("/arm-io/aop-gpio", "/arm-io/gpio0", "/arm-io/nub-gpio0", "/arm-io/smc-gpio"):
    try:
        node = u.adt[path]
    except KeyError:
        continue
    for i in range(len(node.reg)):
        base, size = node.get_reg(i)
        print(f"[n1gpio] {path}[{i}] {base:#x}+{size:#x}")
        hv.trace_range(irange(base, size), mode=TraceMode.ASYNC, read=False, write=True)
