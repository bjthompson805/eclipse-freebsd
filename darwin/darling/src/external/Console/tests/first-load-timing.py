#!/usr/bin/env python3
# This file is part of Darling.
#
# Copyright (C) 2026 Lubos Dolezel
#
# Darling is free software: you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation, either version 3 of the License, or
# (at your option) any later version.
#
# Darling is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
# GNU General Public License for more details.
#
# You should have received a copy of the GNU General Public License
# along with Darling.  If not, see <http://www.gnu.org/licenses/>.

"""Measures how long Console takes to show its messages, and how much CPU it uses doing so.

Run on the Linux host with the Darling container available (`darling` on PATH) and a display of your own:
an Xvfb (DISPLAY set) or a headless sway (WAYLAND_DISPLAY and XDG_RUNTIME_DIR set, grim installed). The display
should have a plain light background and no other windows. Fill the ASL store first (a few hundred thousand
messages, written with syslog(3)) to see what a large store costs.

    first-load-timing.py [--backend x11|wayland] [--app GUESTPATH] [--seconds 40] [--label NAME]

It starts Console, takes a screenshot about every 100 ms and reports

  window      seconds until the window is on the screen,
  populated   seconds until the table shows messages (the amount of text on the screen reaches 80 percent
              of what it settles at),
  settled     seconds until the process has been idle for 3 s,
  cpu         CPU seconds (all threads) used until populated and until settled.

The numbers of different runs are comparable on the same display size, not absolute."""

import argparse
import io
import os
import signal
import subprocess
import sys
import time

from PIL import Image, ImageGrab

TICKS = os.sysconf("SC_CLK_TCK")


def grab(backend):
    if backend == "wayland":
        out = subprocess.run(["grim", "-t", "ppm", "-"], capture_output=True, check=True).stdout
        return Image.open(io.BytesIO(out)).convert("L")
    return ImageGrab.grab(xdisplay=os.environ["DISPLAY"]).convert("L")


def stats(img):
    """(pixels that are not background, dark pixels such as text): both counted on a reduced histogram"""
    h = img.histogram()
    total = sum(h)
    return total - sum(h[245:]), sum(h[:100])


def find_pid(mark):
    for name in os.listdir("/proc"):
        if not name.isdigit():
            continue
        try:
            with open("/proc/%s/environ" % name, "rb") as f:
                env = f.read()
            if (b"\0" + mark.encode() + b"\0") not in (b"\0" + env):
                continue
            with open("/proc/%s/comm" % name) as f:
                comm = f.read().strip()
            with open("/proc/%s/cmdline" % name, "rb") as f:
                cmd = f.read()
        except OSError:
            continue
        if b"Console" in cmd and comm != "darling":
            return int(name)
    return None


def cpu_seconds(pid):
    try:
        with open("/proc/%d/stat" % pid) as f:
            fields = f.read().rsplit(")", 1)[1].split()
        return (int(fields[11]) + int(fields[12])) / TICKS
    except (OSError, IndexError):
        return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--backend", choices=["x11", "wayland"], default="x11")
    ap.add_argument("--app", default="/Applications/Utilities/Console.app/Contents/MacOS/Console")
    ap.add_argument("--seconds", type=float, default=40)
    ap.add_argument("--label", default="")
    a = ap.parse_args()

    mark = "CONSOLE_TIMING_%d=1" % os.getpid()
    base = grab(a.backend)
    base_ink = stats(base)[0]

    cmd = ["darling", "shell", "env", mark, "DARLING_APPKIT_BACKEND=" + a.backend, a.app]
    if a.backend == "x11":
        cmd.insert(3, "DISPLAY=" + os.environ["DISPLAY"])
    t0 = time.monotonic()
    proc = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                            start_new_session=True)
    pid = None
    samples = []        # (t, ink, dark, cpu)
    while time.monotonic() - t0 < a.seconds:
        t = time.monotonic() - t0
        if pid is None:
            pid = find_pid(mark)
        ink, dark = stats(grab(a.backend))
        samples.append((t, ink, dark, cpu_seconds(pid) if pid else 0.0))
        time.sleep(0.05)

    if pid:
        os.kill(pid, signal.SIGTERM)
    try:
        os.killpg(proc.pid, signal.SIGTERM)
    except OSError:
        pass

    window = next((s for s in samples if s[1] - base_ink > 50000), None)
    tail = sorted(s[2] for s in samples[-20:])
    plateau = tail[len(tail) // 2]
    populated = next((s for s in samples if window and s[0] >= window[0] and s[2] >= 0.8 * plateau and s[2] > 0), None)
    # the first time the CPU counter stops moving for 3 s
    settled = None
    for i, s in enumerate(samples):
        later = [x for x in samples[i:] if x[0] <= s[0] + 3]
        if later[-1][0] < s[0] + 2.9:
            break
        if pid and s[0] > 1 and later[-1][3] - s[3] < 0.05:
            settled = s
            break
    print("%s backend=%s window=%s populated=%s settled=%s cpu_populated=%s cpu_settled=%s text_plateau=%d" % (
        a.label, a.backend,
        "%.2f" % window[0] if window else "none",
        "%.2f" % populated[0] if populated else "none",
        "%.1f" % settled[0] if settled else "none",
        "%.2f" % populated[3] if populated else "none",
        "%.2f" % settled[3] if settled else "none", plateau))
    return 0 if populated else 1


if __name__ == "__main__":
    sys.exit(main())
