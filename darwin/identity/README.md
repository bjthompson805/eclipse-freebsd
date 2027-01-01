# macOS identity for darwin.ko

What darwin.ko tells Darwin programs about the system, and where each value
comes from. Nothing here is inferred: it is read from the macOS 27 stub FreeBSD
boots from, from this Mac's ADT, or (for hardware) from the main macOS, using
`darwin-identity.sh` on the transfer partition (the FAT32 partition both systems
mount; run on the main macOS, 2026-12-03; the stub can't boot macOS since its
boot object is m1n1).

## OS: the macOS 27 stub

These are what Darling's programs are told. In the Apple root's jail the five
that change with macOS (osrelease, version, osversion, osproductversion,
iossupportversion) are its own macOS's, which the `darwin` service reads at
each start (`apple_version`, `compat.darwin.macos`).

| Value | | Source |
|---|---|---|
| kern.ostype | `Darwin` | stub kernelcache version string |
| kern.osrelease | `27.2.0` | stub kernelcache version string |
| kern.version | `Darwin Kernel Version 27.2.0: Wed Oct 14 23:48:06 PDT 2026; root:xnu-13432.41.4~25/RELEASE_ARM64_T8142` | stub kernelcache (Preboot boot set B328BB3C…, IM4P krnl, lzfse), `@(#)VERSION:` string |
| kern.osversion | `26B131` | stub `SystemVersion.plist` ProductBuildVersion |
| kern.osproductversion | `27.2.1` | stub `SystemVersion.plist` ProductVersion |
| kern.iossupportversion | `27.2` | stub `SystemVersion.plist` iOSSupportVersion |
| SystemVersion.plist | `stub-macos27-SystemVersion.plist` | stub Preboot `AE10477F…/restore/SystemVersion.plist` (the stub's System volume mounted without its sealed contents) |

Not read: the stub Preboot's `cryptex1/current/SystemVersion.plist` (differs
only with a Rapid Security Response installed).

From the main macOS (26.4, 25E246), the same on any release build:
kern.osrevision `199506`, kern.osreleasetype `User`, kern.secure_kernel `0`,
hw.ephemeral_storage `0`. kern.osvariant_status is a quad launchd sets once;
xnu reads 0 until then, and there is no launchd here, so 0.

## Hardware

xnu on macOS arm64 (apple-oss-distributions/xnu main, bsd/kern/kern_mib.c and
iokit/Kernel/IOPlatformExpert.cpp; Darling's older xnu agrees):

- hw.machine `arm64`: a literal in sysctl_hw_generic (also main macOS `uname -m`).
- hw.model and hw.product `Mac17,4`: PEGetProductName, i.e. the ADT root `model`.
- hw.target `J815AP`: PEGetTargetName, i.e. the first ADT root `compatible`
  string, with any "AAPL," prefix stripped.
- hw.targettype `J815`: ADT root `target-type`, and main macOS.
- `main-macos26.4-hw-machdep.txt`: main macOS `sysctl -a`, hw.* and machdep.cpu.*.

hw.optional.arm.caps is a 10-byte bitmap (CAP_BIT_NB 80), not a quad:
sysctl_hw_caps sets bit n in byte n/8 for each hw.optional.arm flag, with the
numbers from osfmk/arm/cpu_capabilities_public.h. All 57 bits public xnu names
agree with the per-flag values in the macOS 26.4 dump. The dump's first 8
bytes (0xbffe7fd7ffffefff) also have bits 38, 39, 44–46, 59–61 and 63 set,
which public xnu doesn't name. The 12 flags public xnu has no bit for are all
SME or MTE (FEAT_SME2p1, SME_F16F16, SME_B16B16, SVE_B16B16, the MTE ones),
and darwin.ko reports those as 0, so it leaves those bits 0.

## Where darwin.ko differs from macOS, and why (this port's choices)

- hw.pagesize: FreeBSD's page size (4096), not macOS's 16384: it must match the
  commpage and what mmap actually aligns to.
- hw.tbfrequency: the counter frequency darwin.ko's mach_timebase_info is
  built on (CNTFRQ_EL0, 1 GHz here), not macOS's 24000000.
- hw.ncpu/activecpu/memsize and the like: what FreeBSD has.
- hw.memsize: FreeBSD's real memory (16468815872), not the 17179869184 of
  DRAM macOS reports.
- hw.optional.*: macOS's values, except features FreeBSD doesn't support for
  user programs, which are 0: SME (FreeBSD 15.1 has no SME state handling,
  arm64/vfp.c) and MTE (no tagged memory). The caps bitmap follows the flags.
- hw.optional.watchpoint/breakpoint: 0 (macOS 4/6). Debuggers reach these
  through Mach debug thread state, which darwin.ko doesn't provide.
- hw.cpusubtype: 0, CPU_SUBTYPE_ARM64_ALL. macOS reports this CPU's subtype,
  2 (arm64e), to every process, but darwin.ko runs only arm64 slices.
- MIB numbers: xnu's fixed numbers where it has them. xnu numbers OID_AUTO
  entries at boot from 100; darwin.ko uses {top, 0x1000 + table index}, which
  sysctlnametomib returns.
- Names darwin.ko doesn't know: ENOENT, logged with compat.darwin.debug, not
  FreeBSD's answer, whose layout may differ. The exception is this port's own
  mach.* and compat.darwin.* names; Darwin has no sysctls under either.
- Writes: EPERM. On macOS only launchd can set kern.osproductversion and the
  like, once.
