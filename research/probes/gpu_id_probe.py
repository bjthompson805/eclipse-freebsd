#!/usr/bin/env python3
# WARNING: wedged m1n1 (endless fault dump, manual power cycle) when run with the GPU power-gated.
# Do not run as is: arm the watchdog and power ps_gfx first.
# Read-only: J815 GPU ID and core-mask registers (Aurora regs.rs get_gpu_id, G17 path) and the
# live ADT sgx/gfx properties the M5 board profile depends on. No writes, no power changes.
from m1n1.setup import *
sgx = u.adt["/arm-io/sgx"]
base = sgx.get_reg(0)[0]
print(f"sgx base 0x{base:x}", flush=True)
for name, off in (("ID_VERSION", 0xd04000), ("ID_UNK08", 0xd04008), ("ID_COUNTS_1", 0xd04010),
                  ("ID_COUNTS_2", 0xd04014), ("ID_UNK18", 0xd04018), ("ID_CLUSTERS", 0xd0401c),
                  ("PERF_CONTROL", 0xe0141c), ("PERF_MAP", 0xe01480),
                  ("CORE_MASK0", 0xe01500), ("CORE_MASK1", 0xe01504), ("CORE_MASK2", 0xe01508)):
    try:
        print(f"{name:13} 0x{p.read32(base + off):08x}", flush=True)
    except Exception as e:
        print(f"{name:13} fault: {e}", flush=True)
for k in ("perf-states", "active-mcc-bit-vector", "gpu-num-perf-states", "perf-state-count",
          "gpu-perf-base-pstate", "gpu-pwr-sample-period-aic-clks", "gpu-idleoff-standby-timer"):
    v = getattr(sgx, k, None)
    print(f"sgx {k}: {v}", flush=True)
print("sgx props:", sorted(sgx._properties.keys()) if hasattr(sgx, "_properties") else "", flush=True)
t = getattr(u.adt["/arm-io/aon-ptd"], "ptd_data_table", None)
if t is not None:
    i = bytes(t).find(b"RT0g")
    print("aon RT0g:", bytes(t)[i:i + 12].hex() if i >= 0 else None, flush=True)
