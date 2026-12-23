#!/usr/bin/env python3
# Log the hypervisor vUART (/dev/cuaU1) in raw mode and optionally drive a U-Boot prompt.
# Usage: vuart_console.py <logfile> <secs> [cmdline]
#   cmdline is typed at the first "=>" prompt; at the next prompt "reset" is sent and we exit,
#   so the Mac reboots right away instead of waiting for the watchdog.
import sys, time, serial
log, secs = sys.argv[1], float(sys.argv[2])
cmds = [sys.argv[3]] if len(sys.argv) > 3 and sys.argv[3] else []
dev = None
t_end = time.time() + secs
while dev is None and time.time() < t_end:
    try:
        dev = serial.Serial("/dev/cuaU1", 115200, timeout=0.2)  # pyserial sets raw, no echo
    except serial.SerialException:
        time.sleep(0.5)
buf = b""
with open(log, "wb") as f:
    f.write(f"[vuart_console: cmds={cmds!r}]\n".encode()); f.flush()
    while dev and time.time() < t_end:
        try:
            d = dev.read(4096)
        except serial.SerialException:
            break
        if not d:
            continue
        f.write(d); f.flush(); buf = (buf + d)[-512:]
        # (U-Boot's \e[6n size query is left unanswered; answering it stalled U-Boot)
        if b"=>" in buf[-16:]:
            time.sleep(0.5)
            c = cmds.pop(0) if cmds else "reset"
            f.write(f"\n[vuart_console: sending {c!r}]\n".encode()); f.flush()
            for ch in c.encode() + b"\r":  # type slowly: the emulated UART buffers ~1 char
                dev.write(bytes([ch])); dev.flush(); time.sleep(0.03)
            buf = b""
            if c == "reset":
                time.sleep(1)
                break
