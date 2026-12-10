#!/usr/bin/env python3
# Print the iBoot / system firmware versions from the live ADT.
from m1n1.setup import *
c = u.adt["/chosen"]
for k in ("firmware_version", "system_firmware_version"):
    v = getattr(c, k, None)
    print(k, bytes(v).split(b"\0")[0].decode() if isinstance(v, (bytes, bytearray)) else v, flush=True)
