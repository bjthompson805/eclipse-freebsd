#!/usr/bin/env python3
# Bring the iBoot-preloaded AOP up through RTKit from the m1n1 proxy and leave it running.
import sys, pathlib, os
sys.path.append(os.path.expanduser('~/code/m1n1/proxyclient'))
from m1n1.setup import *
from m1n1.hw.dart import DART
from m1n1.fw.aop.client import AOPClient

p.pmgr_adt_power_enable("/arm-io/aop")
p.pmgr_adt_power_enable("/arm-io/dart-aop")
dart = DART.from_adt(u, "/arm-io/dart-aop",
                     iova_range=(u.adt["/arm-io/dart-aop"].vm_base, 0x1000000000))
dart.initialize()
aop = AOPClient(u, "/arm-io/aop", dart)
aop.update_bootargs({'p0CE': 0x20000, 'laCn': 0x0, 'tPOA': 0x1, 'gila': 0x80})
aop.verbose = 1
#p.dapf_init_all()  # crashes m1n1 on M5
aop.asc.OUTBOX_CTRL.val = 0x20001
aop.start()
print("AOP started; endpoints:", sorted(hex(e) for e in aop.epmap) if hasattr(aop, 'epmap') else '?')
aop.work_for(1.0)
print("cpu_control", hex(p.read32(0x390600044)))
