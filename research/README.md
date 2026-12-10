# Research

The probes, tracers and one-off experiments the M5 bring-up was done with.
None of it is needed to build or install the system; it is here because the
next Mac will need the same kind of work (see
[docs/porting.md](../docs/porting.md)), and because each script records how
a question was answered.

They are kept as they were used. Most run on the host against m1n1's proxy
(`PYTHONPATH=boot/m1n1/proxyclient`, `M1N1DEVICE=/dev/cuaU0`, the Python in
`obj/venv`), some as hypervisor scripts (`run_guest.py -m <script>`), some as
RAM-root `rc` files. Scripts written for the original layout refer to it:
`~/m1n1-env` was this repository's predecessor (its `freebsd/` is now
`tools/hv` and `boot`), `~/code/m1n1` is `boot/m1n1`, and
`~/code/freebsd-src-m5` is `freebsd/src`. Values that identified the
reference Mac (serial numbers, addresses) have been replaced.

## `hv-trace/`: macOS under the hypervisor

m1n1 can run macOS as a guest and trap its accesses to chosen MMIO ranges.
These scripts (`run_guest.py -m`) recorded what macOS does, which the
FreeBSD drivers then reproduce: the N1 Wi-Fi/Bluetooth chip's PCIe, config
space, BARs, IPC rings, GPIOs and SPMI (`hv_trace_n1*.py`), the camera
bring-up (`hv_trace_isp.py`), power-state writes (`hv_trace_pmgr_w.py`),
CPU idle (`hv_trace_idle.py`) and SMC traffic (`hv_trace_smc_safe.py`).
`tools/hv/hvmacos.sh` starts the macOS guest.

## `smp/`: secondary CPUs

The longest investigation: FreeBSD reset the Mac seconds after starting the
secondaries. These probes test, from m1n1 with no OS, what a secondary
keeps across WFI (`smp_wfi_*.py`, `smp_sysreg_diff.py`, `wfxt_regs*`), the
CTRR and CTXR ranges (`ctrr_read.py`, `smp_ctrr.py`, `smp_ctxr.py`), SPRR,
TLB broadcast, DC ZVA and cache maintenance, and park secondaries with
FreeBSD's MMU setup (`smp_mmu_park.py`, `smp_park_test.py`). `smp-try.sh`,
`smp-bisect.sh` and `smp-time.sh` boot native experiments and read a
failed boot's message buffer from RAM in the next proxy window. (One lesson
is in `smp_mmu_park.py`'s history: a watchdog value overflowing 32 bits
made every run look like a hardware reset.)

## `n1/`: Wi-Fi and Bluetooth chip

Bringing the internal PCIe link up from the state iBoot leaves
(`pcie_probe.py`, `pcie_recon.py`, `pcie_up.py`, `pcie_init_test.py`),
finding which image pages the chip's ROM and firmware read by leaving holes
in the DMA mappings (`n1probe*.sh`, `n1bisect*.sh`, `n1holes.py`,
`n1trace.py`), replaying Bluetooth initialization line by line
(`n1bt-bisect.sh`), and decoding traces (`n1_bt_decode.py`,
`pklg_decode.py` for macOS PacketLogger files, `spmi_decode.py`).

## `probes/`: other blocks, from the proxy

Read-only snapshots and first bring-ups: the SSD coprocessor
(`ans_probe.py`, `nvme_m1n1_test.py`), the keyboard and trackpad processor
(`mtp_*.py`), the always-on processor (`aop_up.py`), the USB DART
(`dart_probe.py`), the GPU's identity (`gpu_id_probe.py`), every SMC key
(`smc_dump.py`, `smc_gp.py`), the PMU clock (`rtc_probe.py`), the watchdog
(`wdt_probe.py`), whether RAM survives a watchdog reset (`dram_persist.py`,
`ramprobe.py`: it does not), and a disassembler for dyld shared cache ranges
(`dsc_dis.py`).

## `hv-diag/`: diagnostic RAM roots and boot loops

Regression RAM roots for the SSD (`ssd-read.rc`, `zfs-iotest.rc`) and USB
DART (`usb0-dart.rc`), a reporting RAM root that sends the kernel's state to
the host (`report.rc`, `mfs-report.sh`), soak loops (`soak_catch.sh`),
unattended native boots (`proxy-try.sh`, `try-then-dump.sh`) and a stall
watcher for hypervisor runs.

## `agx_graph/`, `agx_fw_test/`: GPU firmware structures

`agx_graph` builds Aurora's Rust firmware-object encoders on the host and
dumps the structures they produce, which generated the FreeBSD GPU driver's
queue and render-install tables; `agx_fw_test` checks the C driver against
them (it needs Aurora's Linux tree at a fixed commit; see its README).

## `drm-stage/`: display and GPU from user space

Small programs from bringing up the desktop on the display and GPU drivers:
list the KMS planes (`planes.c`) and scan out a buffer (`scanout.c`), share
a GPU buffer with the display through PRIME (`prime.c`), and list EGL
devices (`probe.c`).

## `early/`, `dtb/`

The first days: the hands-off test loop (`mtest.sh`), U-Boot "breadcrumbs"
that encode progress in the watchdog's reset delay when nothing else can
report (`crumbtest.sh`, `crumbs-map.txt`), FreeBSD's first boot log, and the
device-tree variants used along the way.
