#!/usr/bin/env python3
# Which write restarts the T8142 primary WDT count? Arm, try each kick, read COUNT back; disarm at the end.
import time
from m1n1.setup import *
COUNT, ALARM, CTL = 0x10, 0x14, 0x1c
b = u.adt["/arm-io/wdt"].get_reg(0)[0]
r = lambda o: p.read32(b + o)
def show(t): print(f"{t:28s} count {r(COUNT)/24e6:7.3f} s alarm {r(ALARM)/24e6:6.1f} s ctl {r(CTL):#x}", flush=True)
show("initial")
p.write32(b + ALARM, 30 * 24000000); p.write32(b + COUNT, 0); p.write32(b + CTL, 4)
show("armed 30 s"); time.sleep(2); show("+2 s")
p.write32(b + COUNT, 0); show("COUNT=0 while armed")
time.sleep(1)
p.write32(b + CTL, 0); p.write32(b + COUNT, 0); p.write32(b + CTL, 4); show("CTL0, COUNT=0, CTL4")
time.sleep(1); show("+1 s")
p.write32(b + CTL, 0); show("CTL=0"); time.sleep(1); show("+1 s disarmed")
p.write32(b + COUNT, 0); show("COUNT=0 disarmed")
p.write32(b + CTL, 4); show("CTL=4"); time.sleep(1); show("+1 s")
p.write32(b + CTL, 0); show("disarmed (end)")
