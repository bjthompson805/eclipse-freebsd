#!/usr/bin/env python3
# Start all secondary CPUs from m1n1 and report which came up, then reboot.
from m1n1.setup import *
import time
p.smp_start_secondaries()
time.sleep(1)
print("ALIVE:", [i for i in range(10) if p.smp_is_alive(i)], flush=True)
p.reboot()
