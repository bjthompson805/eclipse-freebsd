# run_guest.py -m: trace what the guest does around CPU idle on T8142.
# The ADT gives every cpu node function-cpu_idle = pmgr:cpuI() and per-core
# register blocks (cpu-impl-reg, cpm-impl-reg, acc-impl-reg). Log every guest
# access to those blocks and to /arm-io/pmgr reg[34] (the cluster power-gate
# words at +0x0 E / +0x60 P). IDLE_TRACE_SYSREGS=1 also traps every
# implementation-defined system register (HCR_EL2.TIDCP) so the Python handler
# logs them ("Pass: msr ..."); noisy, use for a short run.
import os

from m1n1.utils import irange
from m1n1.hv import TraceMode

dt = u.adt
zones = {}

base, size = dt["/arm-io/pmgr"].get_reg(34)
zones[(base, size)] = "pmgr34"
for node in dt["/cpus"]:
    for prop in ("cpu_impl_reg", "cpm_impl_reg", "acc_impl_reg"):
        val = getattr(node, prop, None)
        if val is None:
            continue
        addr, sz = val
        # IDLE_TRACE_CPM_FROM=0x4000: skip the CPM's first page (xnu polls +0x18
        # hundreds of times a second per core; with 10 CPUs that floods the log).
        skip = int(os.environ.get("IDLE_TRACE_CPM_FROM", "0"), 0) if prop == "cpm_impl_reg" else 0
        zones.setdefault((addr + skip, sz - skip), f"{node.name}.{prop}")

for (addr, sz), name in sorted(zones.items()):
    try:
        hv.trace_range(irange(addr, sz), mode=TraceMode.ASYNC, read=True, write=True, name=name)
        print(f"[idletrace] {name}: {addr:#x}+{sz:#x}")
    except Exception as e:
        print(f"[idletrace] {name}: {addr:#x}+{sz:#x} NOT traced: {e}")

if os.environ.get("IDLE_TRACE_SYSREGS") == "1":
    from m1n1.sysreg import HCR, HCR_EL2
    hcr = HCR(hv.u.mrs(HCR_EL2))
    hcr.TIDCP = 1
    hv.u.msr(HCR_EL2, hcr.value)
    print("[idletrace] HCR_EL2.TIDCP=1: implementation-defined sysregs trap to the HV")
