# Porting to another Mac

How the M5 was brought up, for whoever takes this to the next Apple silicon
Mac. The tools are in `tools/hv` and `research/`.

## The method

1. **Get m1n1 running as the stub's boot object** in proxy mode
   ([install.md](install.md) step 3). From then on the host can read and
   write the Mac's memory and registers, run code on it, and chainload
   images, over USB, without touching the SSD.
2. **Dump the Apple Device Tree** (`python -m m1n1.adt -r -a out.bin` from
   `boot/m1n1/proxyclient`) and compare it with the Linux device tree for the
   board (Aurora Silicon has the M4 and M5 ones). `tools/adt` pulls the
   memory carve-outs, the DCP and GPU nodes and the firmware versions out of
   it. The dump holds the Mac's serial numbers and MAC addresses; keep it
   private.
3. **Make a hands-off loop.** The Mac's watchdog resets it into the proxy
   again (`tools/hv/wdt_arm.py`), so a hung test costs a minute, not a trip
   to the power button. `tools/build/dev.sh` builds a kernel and boots it
   under the hypervisor in about a minute.
4. **Run FreeBSD under m1n1's hypervisor** (`tools/hv/run.sh`) with its
   console on the hypervisor's virtual UART, before anything works natively.
   This is where the AIC, the timers, SMP, the SSD and USB were brought up.
5. **Trace macOS** under the same hypervisor (`tools/hv/hvmacos.sh`, with
   the stub's kernelcache and boot firmware from `tools/firmware`) to see
   what it does with a block, then do the same. `research/hv-trace` has the
   tracers.
6. **When there is no output at all**, encode progress elsewhere: U-Boot's
   breadcrumbs set the watchdog delay from a step counter, so the reset time
   tells how far it got (`research/early/crumbtest.sh`); a native FreeBSD
   that resets can leave its message buffer in RAM for the next proxy window
   to read (`research/smp/smp-try.sh`).
7. **Native boots** through the proxy (`boot/native.sh`) once the kernel runs
   under the hypervisor; the hypervisor hides some problems (the SMP resets
   were native-only).

## What another Mac needs

- **m1n1**: the SoC's CPU start, its CTRR ranges, the firmware hand-off
  regions for the GPU and display, and the iBoot version's DCP interface.
- **U-Boot**: the SoC's memory map in `arch/arm/mach-apple/board.c`, and the
  NVMe register layout if it differs.
- **The device tree**: Aurora Silicon's or Asahi's, after the C preprocessor,
  in `boot/dts`.
- **Drivers**: most of `sys/arm64/apple` matches on compatible strings that
  name the SoC (`apple,t8142-*`); each needs checking against the new SoC.
  `apple_n1.c` has a table of boards (J815 and J813 so far) with their
  firmware names and platform IDs.
- **Firmware**: the per-board values in `tools/installer/eclipsefw.c` (the
  Wi-Fi patch bay, `n1_apb()` and `n1_bpb()`), the board and model in
  `system/eclipse-firmware` (the trackpad firmware), the camera sensor's
  setfile.
- **GPU**: the firmware's structures change with each GPU generation and
  firmware version; `research/agx_graph` generates the tables from Aurora's
  encoders.

## Rules that paid off

- Port from the Linux drivers (Aurora Silicon, Asahi) and check against
  macOS traces; when they disagree, macOS wins.
- Reproduce macOS's sequence exactly before simplifying it: the N1 chip
  accepted its image only once it was laid out byte for byte as macOS's
  daemon does it.
- Keep a single source of truth for facts about the hardware: where a value
  came from (ADT, trace, Apple source, measurement) goes next to it.
