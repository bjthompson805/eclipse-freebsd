# Building

Every script reads `tools/env.sh`, which points at the trees in this
repository and puts all output under `obj/` (or `$OBJ`). Machine-specific
and private values (the Mac's address, Wi-Fi, the target partition) go in
`local.env`; see `local.env.example`. Nothing outside the repository and
`obj/` is written, except by the install scripts, which say so.

`tools/setup-host.sh` installs what the builds need from FreeBSD's
packages. The same scripts work on the Mac itself and, for the boot pieces,
kernel and world, on an amd64 FreeBSD host.

## Boot

| Script | Builds | Output |
|---|---|---|
| `boot/build-m1n1.sh` | m1n1 (C with base clang and lld, Rust with rustup's `aarch64-unknown-none-softfloat`) | `boot/m1n1/build/m1n1.bin` |
| `boot/build-uboot.sh [normal\|crumbs]` | U-Boot with `boot/u-boot-m5.config`; `crumbs` encodes progress in watchdog delays, for debugging hangs before any console | `obj/u-boot-<variant>/u-boot-nodtb.bin` |
| `boot/build-dtb.sh` | The J815 device trees and the audio overlays (GNU dtc from ports) | `obj/dtb/` |
| `boot/mkimage.sh` | The boot object: packed m1n1, DT with U-Boot's boot command, loader RAM disk, U-Boot | `obj/boot/eclipse-boot.bin` |

`tools/toolchain/` makes base clang and lld look like an
`aarch64-none-elf` toolchain (symlinks) and supplies the freestanding
headers base clang lacks.

## FreeBSD

| Script | Builds | Output |
|---|---|---|
| `tools/build/kbuild.sh` | The `GENERIC-MACH` kernel, incrementally; `MODULES=1` also builds `sys/modules` (ZFS, the Apple drivers, `mach.ko`, `darwin.ko`) | `obj/<path of freebsd/src>/arm64.aarch64/sys/GENERIC-MACH/` |
| `tools/build/modbuild.sh MOD...` | Single modules, for `kldload` tests | `obj/kmod-GENERIC-MACH/` |
| `tools/build/drmkbuild.sh` | drm-kmod: the DRM core, `appledrm` (display), `agxdrm` (GPU) | `obj/drm-kmod/` |
| `tools/build/world.sh` | FreeBSD's userland, installed unprivileged with a METALOG | `obj/world/` |
| `tools/build/install-kernel.sh` | Installs the kernel, its modules and drm-kmod's (as root) | `/boot/kernel` or `/boot/$INSTKERNNAME` |
| `freebsd/ports/build.sh` | The patched ports, as packages, installed and locked (on the Mac, for development) | |
| `tools/pkg/build.sh` | The package repository installed systems use: the patched ports and Mesa (`freebsd/ports`, `graphics/mesa`), built by poudriere against FreeBSD's quarterly packages, signed with `~/.config/eclipse-freebsd/pkg.key` | `obj/pkg/repo/` |
| `tools/pkg/publish.sh` | Uploads that repository to the `packages-15-aarch64` GitHub release (`system/pkg/eclipse.conf`) | |

`KERNCONF` selects another kernel configuration. The kernel and modules take
about six minutes on the M5.

The package repository needs rebuilding (`tools/pkg/build.sh`, then
`publish.sh`) after a change to one of those ports or to Mesa, and whenever
FreeBSD's quarterly packages move a library ours link against, at the
latest when a new quarterly branch starts (January, April, July, October):
until then, `pkg upgrade` on installed systems may hold those packages back.
Bump a port's `PORTREVISION` when its patches change; Mesa's version is the
time of its last commit.

The kernel's M5 drivers live in `freebsd/src/sys/arm64/apple/`, the Mach
and Darwin code in `sys/compat/mach` and `sys/compat/darwin`. drm-kmod's
Apple drivers are in `freebsd/drm-kmod/apple` (display: a port of the DCP
driver) and `freebsd/drm-kmod/agx` (GPU: the drm/asahi UAPI on FreeBSD's
own `apple_agx` firmware interface).

## Graphics

| Script | Builds |
|---|---|
| `graphics/build-mesa.sh host` | Honeykrisp and the build-time tools (`mesa_clc`, `asahi_clc`, `vtn_bindgen2`), plus `air2nir` and `air_agx` for Metal shader work, in `obj/mesa-host` |
| `graphics/build-mesa.sh system` | The desktop Mesa: Vulkan and the asahi OpenGL driver, EGL, GBM, for Wayland and X11, staged in `obj/mesa-system-dest` |
| `graphics/install-mesa.sh` | Installs that over the `mesa-libs` and `mesa-dri` packages and locks them (as root) |

The reference Mac runs this tree's GBM, Gallium and Vulkan libraries with
the packaged EGL and GLX; `install-mesa.sh` installs the whole set from one
build instead.

## Darwin

| Script | Builds |
|---|---|
| `darwin/build.sh [cli\|native\|mesa\|gui]` | Darling, the Mach-O host libraries, Mesa for Darwin, then Darling with its GUI frameworks; see [darwin.md](darwin.md) |
| `darwin/install.sh USER` | Installs the Darling root into `/compat/darling` and sets up the `darwin` service (as root) |
| `darwin/metal/mesa-darwin.sh` | Mesa's Metal backend (Indium on AGX) as Mach-O |
| `darwin/metal/mesa-darwin-gl.sh` | Mesa's OpenGL and EGL as Mach-O |

Darling builds in about twenty minutes on the M5. ld64 occasionally crashes
on a link; a second `ninja` run links it (`darwin/build.sh` retries once).

## Other

- `audio/speakersafetyd`: `make install-freebsd` (Rust, from crates.io).
- `src/n1wifi`: `make && sudo make install`; Wi-Fi status, scans and joins
  through `/dev/n1wifi`.
- `tests/gpu`: Vulkan and DRM tests from the GPU bring-up, and the Vulkan
  CTS runner.
- `darwin/tests`: the Darwin layer's tests; see [darwin.md](darwin.md#tests).
