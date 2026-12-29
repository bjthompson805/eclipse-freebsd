# Eclipse FreeBSD

## Documentation

- [docs/install.md](docs/install.md): installing, from an empty Mac to a running system
- [docs/building.md](docs/building.md): building each part
- [docs/hardware.md](docs/hardware.md): every device, its driver and status
- [docs/boot.md](docs/boot.md): the boot chain in detail
- [docs/darwin.md](docs/darwin.md): the Darwin layer
- [docs/porting.md](docs/porting.md): how the M5 was brought up, for the next Mac
- [docs/future.md](docs/future.md): what is still open
- [docs/sources-and-licenses.md](docs/sources-and-licenses.md): where each source tree came from, and its license

## Introduction

FreeBSD on the Apple M5 MacBook Air, with the hardware working and a native
Darwin layer that runs macOS programs — everything needed to build and
install it, in one repository.

```
power on → iBoot → m1n1 → U-Boot → FreeBSD loader → FreeBSD 15.2 (M5 kernel)
                                                     ├─ drivers for the M5's hardware
                                                     ├─ your desktop (Wayland, GPU-accelerated)
                                                     └─ mach.ko + darwin.ko → Darling userland → macOS programs
```

Every piece is here as source: the bootloaders, the FreeBSD kernel and
userland, the display and GPU drivers, Mesa, the Darwin userland, the
patched graphics and input ports, the tools, and the notes on how it was
all made to work. What the builds still fetch is ordinary distribution
material: FreeBSD's packages and release files, the source releases of the
open-source libraries the Darwin GUI links, and Rust crates. Apple's
firmware stays on your Mac, where the scripts here extract it
([details](docs/sources-and-licenses.md)).

Eclipse FreeBSD is the core system: the boot chain, the kernel and its
drivers, the graphics stack and the Darwin layer. It doesn't come with or
depend on a particular desktop ([details](#the-desktop)).

The reference machine is a MacBook Air with the M5 (Mac17,4, board J815,
SoC T8142), 16 GB, macOS 26.4 as the main system.

## What works

| | |
|---|---|
| CPU | All 10 cores (6 efficiency, 4 performance), per-cluster frequency scaling |
| Storage | Internal SSD (ANS2 NVMe) with ZFS root |
| Display | Built-in panel through the DCP display coprocessor (`appledrm`) |
| GPU | `agxdrm` kernel driver; Vulkan (Borealis) and OpenGL (aurora) through Mesa |
| Input | Keyboard, multitouch trackpad with haptic click, keyboard backlight |
| Wireless | Wi-Fi (WPA2) and Bluetooth on the N1 chip |
| Audio | Headphone jack, speakers with speaker protection (`speakersafetyd`) |
| Camera | FaceTime camera through the ISP, as V4L2 `/dev/video0` |
| Power | Battery and AC status, charge limit, thermal sensors, reboot and power-off |
| USB | USB-C host (xHCI behind the USB DART) |
| Desktop | Your choice of Wayland compositor; Hyprland is the tested one ([details](#the-desktop)) |
| macOS programs | Native arm64 Mach-O programs, including AppKit windows, Metal, CoreAudio, networking and TLS |

Not working: the ambient light sensor. Not covered so far: suspend and
resume, external displays, Touch ID. See [docs/hardware.md](docs/hardware.md)
for each device, its driver, and what is still open.

## The Darwin layer

macOS programs run directly on the FreeBSD kernel, with no Linux layer and
no virtual machine:

1. **`mach.ko`**: Mach IPC (ports, messages, tasks and threads), from NextBSD.
2. **`darwin.ko`**: the Mach-O loader, Darwin's arm64 system-call ABI, the
   commpage, and the kernel side of libpthread, workqueues and kqueue.
3. **Apple's open-source userland** (dyld, libSystem, libdispatch, objc4,
   CoreFoundation, launchd), built by Darling's build system for this kernel.
4. **Darling's frameworks** (Foundation, AppKit on Wayland, CoreAudio,
   Security, IOKit), adapted to run natively.
5. **Metal** on the M5 GPU: Darling's Metal.framework over a Metal backend in
   Mesa that compiles Apple's shader IR (AIR) through NIR to AGX machine code.

World of Warcraft's macOS client was the test case that drove this: it
starts, opens its window, and plays its intro cinematic with sound.

To set it up on an installed system, run `sudo eclipse-setup-darling`; no
checkout of this repository is needed. See
[docs/darwin.md](docs/darwin.md#setting-it-up).

## The desktop

Which desktop runs on top is up to you. What the system asks of one:

- **macOS programs open their windows through Wayland**, so they need a
  Wayland compositor. They use extras such as wlr-layer-shell (for the menu
  bar) and wlr-output-management only where the compositor offers them.
  Programs without windows need no desktop.
- **The M5's display needs two workarounds in the compositor**: the panel
  has no XRGB8888 scanout format (start it in ARGB8888), and importing a
  GPU buffer into the display driver (PRIME) can fail, so the compositor
  copies the frame into a dumb buffer instead. `freebsd/ports` carries both
  for Hyprland, the second as an aquamarine patch.

Hyprland is the compositor the reference Mac runs and the only one tested so
far. Others should work once they handle the two points above; none has been
tried yet. The libdrm and libinput patches in `freebsd/ports` are needed
whichever compositor you use. All of these, and Mesa, come from this
system's package repository, which installs know: `pkg install hyprland`
gets the patched builds.

## Repository layout

| Path | Contents |
|---|---|
| `boot/` | m1n1 and U-Boot sources, the J815 device tree, and the scripts that build the boot object macOS installs |
| `freebsd/src/` | FreeBSD 15.2 source with the M5 drivers, Mach and the Darwin ABI |
| `freebsd/drm-kmod/` | The display (`appledrm`) and GPU (`agxdrm`) drivers |
| `freebsd/ports/` | The ports this system patches (libdrm, libinput, Mesa, Hyprland) |
| `graphics/mesa/` | Mesa: Borealis (Vulkan) on FreeBSD, the aurora GL driver, Metal on AGX |
| `darwin/darling/` | Darling, built for the native kernel |
| `darwin/` | The Darwin layer's build, install and tests |
| `audio/speakersafetyd/` | Speaker protection daemon |
| `src/` | Programs written for this system (`n1wifi`, `m5diag`) |
| `system/` | Loader and rc settings, rc.d services |
| `tools/` | Build scripts, the hypervisor workflow, firmware extraction |
| `tests/` | GPU tests and the Vulkan CTS runner |
| `research/` | The probes and tracers used to bring the M5 up |
| `reference/` | World of Warcraft notes, for reference |
| `docs/` | How it works and how to install it |

## How to install

Installing needs only the Mac: [docs/install.md](docs/install.md)
(partitions, a [supported macOS](docs/install.md#supported-macos-versions)
for the stub and firmware in macOS, the boot object from Recovery, then the
installer from the boot menu). Then
[docs/building.md](docs/building.md) for rebuilding parts, and
[docs/darwin.md](docs/darwin.md) for the Darwin layer.

On the M5 itself, the kernel and its modules build in about six minutes,
Darling in about twenty, and Mesa in a few.

## Cloning the repository

```sh
git clone https://github.com/bjthompson805/eclipse-freebsd.git
```

The repository is a few gigabytes, almost all of it the imported source
trees, so the first clone takes a while. A plain clone is what the guides
assume. Git can also fetch only part of a repository (a sparse checkout)
if you really want that, but nothing here needs it.

## License

Eclipse FreeBSD's own files are under the BSD 2-Clause license
([LICENSE](LICENSE)). Each imported source tree keeps its own license; see
[docs/sources-and-licenses.md](docs/sources-and-licenses.md).

## Thanks

This system stands on the work of the Asahi Linux project (m1n1, U-Boot,
the Linux drivers and Mesa's AGX support), Aurora Silicon (M4 and M5 support
in Linux and Mesa), the Darling project, NextBSD and ravynOS (Mach on
FreeBSD), HakiOS (AIR to NIR), and FreeBSD.
