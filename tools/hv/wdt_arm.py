#!/usr/bin/env python3
# Arm the Apple primary watchdog so a hung payload reboots the Mac (back into m1n1).
# Usage: wdt_arm.py [seconds]   (run with proxyclient on PYTHONPATH, M1N1DEVICE set)
import sys
from m1n1.setup import *

WDT_COUNT, WDT_ALARM, WDT_CTL = 0x10, 0x14, 0x1c
TICKS_PER_SEC = 24_000_000

secs = float(sys.argv[1]) if len(sys.argv) > 1 else 30
ticks = int(secs * TICKS_PER_SEC)
assert ticks < 2**32, "max ~178 s"

base = u.adt["/arm-io/wdt"].get_reg(0)[0]
p.write32(base + WDT_ALARM, ticks)
p.write32(base + WDT_COUNT, 0)
p.write32(base + WDT_CTL, 4)
print(f"WDT @ {base:#x} armed: reboot in {secs:g} s unless reset")
