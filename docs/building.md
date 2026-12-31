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
| `tools/build/install-kernel.sh` | Installs the kernel, its modules and drm-kmod's (as root) | `/boot/kernel.N` (the next number, which then starts by default) or `/boot/$INSTKERNNAME` |
| `tools/build/reload-darwin.sh` | Loads the built `darwin.ko` (and `mach.ko`, if it changed) without a restart (as root, with every macOS program closed) | The running kernel, until the next restart |
| `tools/pkg/base.sh` | The base system's packages: `eclipse-kernel`, `eclipse-system`, `speakersafetyd`, and FreeBSD's `FreeBSD-powerd` and `FreeBSD-bluetooth` with this tree's `powerd` and `hccontrol` | `obj/pkg/base/` |
| `tools/pkg/darling.sh` | The Darwin layer's packages, from `darwin/build.sh`'s build: `eclipse-darling` and `eclipse-apple-desktop` | `obj/pkg/darling/` |
| `tools/pkg/build.sh` | The package repository installed systems use: the packages of `base.sh` and `darling.sh`, and the patched ports and Mesa (`freebsd/ports`, `graphics/mesa`), built by poudriere against FreeBSD's quarterly packages, signed with `~/.config/eclipse-freebsd/pkg.key` | `obj/pkg/repo/` |
| `tools/pkg/publish.sh` | Uploads that repository to the `packages-15-aarch64` GitHub release (`system/pkg/eclipse.conf`) | |

The kernel is built with clang 19 or 21: the base `cc` if it is one of them,
otherwise the `llvm19` package (`pkg install llvm19`). See
`tools/build/compiler.sh` for trying another. make does not notice a changed
compiler or changed flags: use another `OBJ`, or remove the kernel's.

`KERNCONF` selects another kernel configuration. The kernel and modules take
about six minutes on the M5.

The package repository needs rebuilding (`tools/pkg/build.sh`, then
`publish.sh`) after a change to one of those ports or to Mesa, and whenever
FreeBSD's quarterly packages move a library ours link against, at the
latest when a new quarterly branch starts (January, April, July, October):
until then, `pkg upgrade` on installed systems may hold those packages back.
Bump a port's `PORTREVISION` when its patches change; Mesa's version is the
time of its last commit.

### Updating FreeBSD

Installed systems take FreeBSD's userland from FreeBSD's own base packages,
and the kernel from ours, so a FreeBSD release or security update needs a
merge into `freebsd/src` and new base packages, not a world build.

`OLD` is the release the tree is based on (it is in
[sources-and-licenses.md](sources-and-licenses.md)), `NEW` the one to merge.
Start with everything committed.

```sh
OLD=15.1.0-p6 NEW=15.2.0
git fetch --depth 1 --no-tags https://github.com/freebsd/freebsd-src.git \
    +refs/tags/release/$OLD:refs/freebsd/old +refs/tags/release/$NEW:refs/freebsd/new
git -c merge.renameLimit=30000 merge-tree --write-tree --name-only \
    --merge-base='refs/freebsd/old^{tree}' \
    HEAD:freebsd/src 'refs/freebsd/new^{tree}' > obj/freebsd-merge.txt
cat obj/freebsd-merge.txt	# the merged tree, then the files with conflicts
git rm -rq freebsd/src
git read-tree -u --prefix=freebsd/src/ $(head -1 obj/freebsd-merge.txt)
```

Resolve the conflicts. The system call tables are generated: resolve only
`sys/kern/syscalls.master`, moving the `lkmnosys` band above FreeBSD's new
calls, then `make -C freebsd/src/sys/kern sysent`. Also read what FreeBSD
changed in the files we change (`sys/dev/nvme` above all): a merge without
conflicts can still be wrong. In 15.2 both sides had added a `cid_base` to
the NVMe queues, and the merged code added it twice.

Then build (`kbuild.sh` with `MODULES=1`, `drmkbuild.sh`,
`boot/build-dtb.sh`), boot the kernel once with `nextboot`, run
`tools/pkg/base.sh`, `darling.sh`, `build.sh` and `publish.sh`. `eclipse-update` moves
installed systems to a new release only when its `eclipse-kernel` is in the
repository. For a security update of `powerd` or Bluetooth, run `base.sh`
again: it starts from FreeBSD's newest package.

### Updating the patched packages

**libdrm, libinput, aquamarine, Hyprland.** Each port in `freebsd/ports` is
FreeBSD's own plus one file, `files/patch-m5`, and a higher `PORTREVISION`.
To take a new version, replace the port with FreeBSD's and put the patch
back (`PT` is a ports tree of the right branch; `tools/pkg/build.sh` keeps
its own under `/usr/local/poudriere/ports`):

```sh
PT=/usr/local/poudriere/ports/main P=x11/libinput
rm -r freebsd/ports/$P
cp -R $PT/$P freebsd/ports/$P
git checkout -- freebsd/ports/$P/files/patch-m5
git add freebsd/ports/$P	# the build takes tracked files only
```

Then set `PORTREVISION` one higher than FreeBSD's (1 if it has none) and
build. A patch that no longer applies stops the build and has to be
rewritten for the new version.

**libva-v4l2_request**, the video decoder's VA-API driver, is a port of our
own (`freebsd/ports/multimedia`). `mesa-dri` depends on it, so that every
desktop has it. To take a new version, set `GH_TAGNAME` to
Aurora's commit and `PORTVERSION` to its version and date, and write the
archive's hash and size into `distinfo`. `tools/avd/build-vadriver.sh`
builds the same commit without poudriere, and `tools/avd/vatest.sh` tests
the result. The kernel's V4L2 headers come from `freebsd/src`: raise
`PORTREVISION` when those change.

**Mesa.** `graphics/mesa` is a whole source tree, not a patch: it is updated
by a three-way merge of that directory, in this repository; no other clone
is needed. Merge Aurora's stable release tags, not its branches, betas or
nightlies. (The current base, 27.0.0 Beta 3, is an exception: the tree was
already past the last stable release.)

`OLD` is the Aurora release the tree is based on (it is in
[sources-and-licenses.md](sources-and-licenses.md)), `NEW` the one to merge.
Start with everything committed.

```sh
OLD=aurora-27.0.0-beta3 NEW=aurora-VERSION

# 1. Fetch the two releases, without their history.
git fetch --depth 1 --no-tags https://github.com/aurora-silicon/mesa.git \
    +refs/tags/$OLD:refs/mesa/old +refs/tags/$NEW:refs/mesa/new

# 2. Merge what changed between them into graphics/mesa. The first line of
#    the output is the merged tree, the next ones the files with conflicts.
git -c merge.renameLimit=30000 merge-tree --write-tree --name-only \
    -X find-renames=25% --merge-base='refs/mesa/old^{tree}' \
    HEAD:graphics/mesa 'refs/mesa/new^{tree}' > obj/mesa-merge.txt
cat obj/mesa-merge.txt

# 3. Put the merged tree in place. The clean removes what builds left there
#    (Python caches, Meson's downloads).
git rm -rq graphics/mesa
git clean -fdXq graphics/mesa
git read-tree -u --prefix=graphics/mesa/ $(head -1 obj/mesa-merge.txt)
```

Resolve the conflicts (`<<<<<<<` markers in the files listed), `git add -f`
them, build, test, commit, and put the new release in
sources-and-licenses.md. The compiler does not find everything: a new
argument of a `libagx` kernel, or a new field of a structure that
`src/aurora/metal` fills, is 0 there without a warning, so compare those
between the two releases.

Everything Eclipse changes in Mesa is one command (`refs/mesa/old` is the
release the tree is based on, fetched as above):

```sh
git diff refs/mesa/old HEAD:graphics/mesa
```

### Kernel sources

The kernel's M5 drivers live in `freebsd/src/sys/arm64/apple/`, the Mach
and Darwin code in `sys/compat/mach` and `sys/compat/darwin`. drm-kmod's
Apple drivers are in `freebsd/drm-kmod/apple` (display: a port of the DCP
driver) and `freebsd/drm-kmod/agx` (GPU: the drm/asahi UAPI on FreeBSD's
own `apple_agx` firmware interface).

## Graphics

| Script | Builds |
|---|---|
| `graphics/build-mesa.sh host` | Borealis (Vulkan) and the build-time tools (`mesa_clc`, `asahi_clc`, `vtn_bindgen2`), plus `air2nir` and `air_agx` for Metal shader work, in `obj/mesa-host` |

The desktop's Mesa (Vulkan and the aurora OpenGL driver, EGL, GBM, for
Wayland and X11) is the `mesa-libs` and `mesa-dri` packages of the
package repository, built from this tree by `tools/pkg/build.sh`.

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

- `audio/speakersafetyd`: `tools/pkg/base.sh` makes its package (Rust, from
  crates.io); `make install-freebsd` installs a build of your own.
- `src/n1wifi`: `make && sudo make install`; Wi-Fi status, scans and joins
  through `/dev/n1wifi`.
- `tests/gpu`: Vulkan and DRM tests from the GPU bring-up, and the Vulkan
  CTS runner.
- `darwin/tests`: the Darwin layer's tests; see [darwin.md](darwin.md#tests).
