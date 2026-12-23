#!/usr/bin/env python3
# Read-only: SMC GPIO keys around gP13 (pci-bridge0 function-reset = pKW4('gP13', 0x800000)).
from m1n1.setup import *
from m1n1.fw.smc import SMCClient
smc = SMCClient(u, u.adt["arm-io/smc"].get_reg(0)[0], None)
smc.start()
smc.start_ep(0x20)
ep = smc.epmap[0x20]
for k in ["gP%02x" % i for i in range(0x10, 0x18)] + ["gP13", "gP0d", "bpli"]:
    try:
        info = ep.get_key_info(k)
        print(k, "info", info, "val", ep.read(k, 4).hex(), flush=True)
    except Exception as e:
        print(k, "err", e, flush=True)
smc.stop()
