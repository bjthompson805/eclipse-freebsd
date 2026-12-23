#!/usr/bin/env python3
# Time how long the m1n1 USB device is gone: prints gone/back timestamps and the gap.
# Usage: usbwatch.py [dev] [max_secs]
import os, sys, time
dev = sys.argv[1] if len(sys.argv) > 1 else "/dev/cuaU0"
limit = float(sys.argv[2]) if len(sys.argv) > 2 else 300
start = time.time()
while os.path.exists(dev):
    if time.time() - start > limit: sys.exit("device never went away")
    time.sleep(0.05)
gone = time.time()
while not os.path.exists(dev):
    if time.time() - gone > limit: sys.exit("device never came back")
    time.sleep(0.05)
back = time.time()
print(f"gone {time.strftime('%T', time.localtime(gone))} back {time.strftime('%T', time.localtime(back))} gap {back - gone:.2f}")
