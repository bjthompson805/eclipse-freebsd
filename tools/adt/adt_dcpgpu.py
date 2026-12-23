#!/usr/bin/env python3
# Print firmware versions/compat of DCP, DCPEXT and GPU nodes from the live ADT.
from m1n1.setup import *
def s(v):
    return bytes(v).split(b"\0")[0].decode(errors="replace") if isinstance(v, (bytes, bytearray)) else v
for k in ("firmware_version", "system_firmware_version"):
    print("chosen", k, s(getattr(u.adt["/chosen"], k, None)), flush=True)
for p in ("/arm-io/dcp", "/arm-io/dcpext0", "/arm-io/dcpext1", "/arm-io/gfx-asc", "/arm-io/sgx"):
    try:
        n = u.adt[p]
    except Exception as e:
        print(p, "missing", e); continue
    for k in ("compatible", "firmware_version", "firmware_compat", "fw_version", "gpu_core", "gpu_rev"):
        if hasattr(n, k):
            print(p, k, s(getattr(n, k)), flush=True)
