# The Darwin layer

arm64 macOS programs run natively on Eclipse FreeBSD: their own dyld and
libSystem, built from Apple's open source, talk to the FreeBSD kernel
through Darwin's system-call ABI. There is no Linux compatibility layer, no
user-space kernel server and no virtual machine. Apple's own closed
userland can run too, as an optional second root (see
[Two Darwin roots](#two-darwin-roots)).

## How it fits together

| Layer | Where | What it does |
|---|---|---|
| `mach.ko` | `freebsd/src/sys/compat/mach`, `sys/sys/mach`, `sys/modules/mach` | Mach IPC: ports, rights, messages, port sets, tasks and threads, the clock service and semaphores. From NextBSD (CMU/OSF Mach by way of NextBSD and ravynOS), made unloadable and extended for Darwin processes |
| `darwin.ko` | `freebsd/src/sys/compat/darwin`, `sys/modules/darwin` | The Mach-O image activator (thin and universal, arm64 and arm64e), Darwin's arm64 syscall ABI (`svc #0x80`, the number in x16, BSD calls ≥ 0, Mach traps < 0), Darwin errno, the commpage, `/compat/darwin` as the root Darwin programs see, the kernel side of libpthread (`bsdthread_*`, `ulock`, psynch, workqueues, `kevent_qos`), signals and Mach exceptions, and translations where structures differ (termios, statfs, sockets, sysctl) |
| Kernel hooks | `sys/arm64/arm64/trap.c`, `sys/kern/kern_event.c`, `sys/arm64/conf/GENERIC-MACH` | The `svc` immediate check, `EVFILT_MACHPORT`, `SV_ABI_DARWIN` |
| Darling's userland (Apple's open source) | `darwin/darling` | dyld, libSystem, Libc, libmalloc, libdispatch, objc4, CoreFoundation, launchd, built by Darling's build system with `DARLING_NATIVE_KERNEL` |
| Frameworks | `darwin/darling` | Foundation, AppKit (Cocotron, with windows and input through any Wayland compositor; tested on Hyprland), CoreAudio (through PulseAudio), IOKit, Security (keychain, TLS), CFNetwork, ImageIO |
| Host libraries | built by `darling/src/native/macho/build-native-libs.sh` | Wayland, X11, cairo, freetype, fontconfig, PulseAudio, ffmpeg and others, built from their sources as Mach-O dylibs in `/compat/darwin/usr/lib/native` |
| Metal | `darwin/darling/src/external/metal`, `graphics/mesa/src/asahi/metal`, `graphics/mesa/src/compiler/air` | Darling's Metal.framework over Indium on AGX: Apple's shader IR (AIR, LLVM bitcode in `.metallib` files) goes through `air2nir` into NIR, then Mesa's AGX compiler; commands go to `agxdrm` like Honeykrisp's |
| OpenGL | `darwin/metal/mesa-darwin-gl.sh` | Mesa's asahi GL driver and EGL as Mach-O, under Darling's OpenGL.framework |

## Two Darwin roots

Darwin programs run against one of two userlands, each in its own root.
They can't be mixed: each has its own dyld, libSystem and frameworks at the
same paths, and a program loads only its own root's.

| | `/compat/darwin`: Darling's userland | `/compat/macos`: Apple's userland |
|---|---|---|
| What it is | Built here from source (`darwin/build.sh`): Apple's open-source pieces (dyld, libSystem, CoreFoundation, launchd) and Darling's reimplementations of the closed frameworks (Foundation, AppKit, Metal over AGX) | Apple's own binaries: the real dyld and the arm64e dyld shared cache (WebKit, AppKit, SkyLight, Foundation), with Apple's command-line tools and daemons |
| Where it comes from | This repository | The user's own Mac: the macOS recovery image on its Recovery partition, read with `tools/apfs-fuse` |
| Ships with the project | Yes: the base every install has | No: Apple's binaries can't be redistributed. An optional extra, made on each machine from that machine's own recovery image |
| ABI | arm64 | arm64e (pointer authentication) |
| How programs see it | `darwin.ko`'s emulation path (`compat.darwin.emul_path`, as the Linuxulator's `/compat/linux`): any Mach-O finds its libraries there, no chroot | A chroot: `sudo env DYLD_SHARED_REGION=private chroot -u $USER /compat/macos /usr/bin/sw_vers` |
| launchd | Darling's (launchd-842), started by the `darwin` service | None yet: Apple's launchd runs only as pid 1 (see [future.md](future.md)) |
| What runs | Everything in this document: the tests, the GUI frameworks, Metal, OpenGL | Toward Safari: so far Apple's shell tools (`ls`, `find`, `date`) and CoreFoundation tools (`sw_vers`, `plutil`); nothing that needs Apple's daemons |

Darling's root can't run Safari: Apple's closed frameworks need Apple's
exact libSystem, objc runtime and shared cache, which Darling reimplements
only in part. Apple's root can't replace Darling's: it can't ship, and
Apple's Metal and graphics drive Apple's GPU kernel driver, which doesn't
exist here (Darling's Metal goes through `agxdrm`).

Making the macOS root is manual for now, from the macOS 27.2.1 (26B131)
recovery image: open the Recovery container (partition 6) with
`tools/apfs-fuse`, copy out `arm64eBaseSystem.dmg` and extract it to
`/compat/macos`; re-link its symbolic links from `readlink` (apfs-fuse
reports their size as 0, so `tar` loses the targets); fill
`System/Volumes/Data` from `System/Library/Templates/Data`; and mount
`devfs` on `/compat/macos/dev`. Safari's own framework isn't in the
recovery image; it will have to be copied from a booted macOS.

Constants and structure layouts come from Apple's sources (xnu, dyld, Libc,
libpthread, from apple-oss-distributions or Darling's copies), the macOS
SDK, or measurements on real macOS, never from guesses. Where the port had
to choose (for example, refusing an unknown sysctl rather than passing it
through), the code says so.

## Building and installing

Everything builds natively on the Mac, against an installed kernel with
`mach.ko` and `darwin.ko` (both build with the kernel). The host libraries
link against an installed Darwin root, and the GUI frameworks link against
the host libraries, so the first build goes in stages:

```sh
sh graphics/build-mesa.sh host        # Mesa's host tools, used by the Mach-O Mesa
sh darwin/build.sh cli                # Darling's command-line component
sudo sh darwin/install.sh $USER       # into /compat/darwin
sh darwin/build.sh native mesa gui    # host libraries, Mesa for Darwin, the GUI frameworks
sudo sh darwin/install.sh $USER
sudo service darwin start
```

`darwin/install.sh` also installs the `darwin` service, which at boot loads
`mach.ko` and `darwin.ko`, prepares the Security daemon's directories, and
starts Darling's launchd for `darwin_user`: launchd starts as root only to
publish its bootstrap port as the system-wide one, then runs as that user,
and so does every job it starts. `memberd` is disabled in launchd's
overrides: it must run as root and would respawn forever.

A Bourne-again shell for the Darwin root comes from Darling's `system`
component (`cmake -DCOMPONENTS=system` in `obj/darling`, then `ninja bash`).

Apple's Metal compiler, which `newLibraryWithSource:` runs, is not part of
Darling: `darwin/metal/fetch-metal-toolchain.sh` copies it from Xcode in
macOS, to be unpacked into
`/compat/darwin/Library/Developer/Toolchains/Metal.xctoolchain`. Programs
that ship compiled `.metallib` files do not need it.

*Note:* these scripts put the steps that were done by hand on the reference
Mac in order. Each stage builds here, but the sequence has not been run from
an empty `/compat/darwin` in one go.

## Running programs

```sh
/compat/darwin/usr/bin/plconvert ...          # any arm64 Mach-O program
"./Some App.app/Contents/MacOS/Some App"      # an app bundle's executable
```

`sysctl compat.darwin.debug=1` logs every call `darwin.ko` does not
implement yet, and every sysctl name it does not translate. `darwin/launchd.sh`
starts launchd by hand when the service is not installed.

## Identity

`darwin.ko` reports the macOS that the stub runs, read from the stub
itself: Darwin 27.2.0, macOS 27.2.1 (26B131), and the hardware identity of
the Mac (`Mac17,4`, `J815AP`). Page size, timebase, CPU count and memory
are FreeBSD's real values. Every value and its source is in
[darwin/identity/README.md](../darwin/identity/README.md).

## Tests

`darwin/tests` holds one test program per area; each prints its checks and
a pass count. On the reference Mac every test passes:

| Area | Tests |
|---|---|
| Mach IPC, threads, signals | `semtest` 41, `thrtest` 13, `sigtest` 10, `psynchtest` 7, `porttest` 44, `thractest` 25, `exctest` 10, `timertest` 18, `psemtest` 19 |
| libdispatch, kqueue | `disptest` 7, `kqdeftest` 14, `kqporttest` 21, `kqusertest` 13, `kqwltest` 31 |
| System calls | `sysctltest` 35, `ioctltest` 33, `fstest` 20, `proctest` 49, `socktest` 42, `spawntest` 15, `procinfotest` 25, `attrtest` 28, `galtest` 49, `bulktest` 19, `audittest` 9 (14 as root), `shmtest` 10, `sptest` 10 |
| Foundation, networking | `foundtest` 10, `wltest` 13, `tlstest` 33, `httpstest` 3, `cstest` 20 |
| GUI, input, audio, images | `guitest` 4, `inputtest` 7, `audiotest` 6, `imgtest` 7 |
| Metal | `mtltest` 136 (compute, render, textures and views, indirect draws, indirect command buffers, scratch) |

Build a C test with `sh semtest.sh <name>`; the Objective-C ones have their
own `<name>.sh`. `dyldrun.sh ./<program>` rebuilds and reloads `mach.ko` and
`darwin.ko`, runs the program under a DTrace fault probe, and prints what it
hit by name. `constprobe.sh` and `abiprobe.c` compare Darwin's and
FreeBSD's constants and layouts. `mtltest` needs the compiled
`.metallib` files from `darwin/metal/test` in `obj/metal-run` (or
`$METAL_RUN_DIR`).

## Status

World of Warcraft's macOS client (WoW: Forever, universal x86_64 and arm64)
was the program that drove the work, and it now starts, compiles its
roughly 600 pipelines (cached on disk after the first start), opens its
window and plays its intro cinematic with sound and subtitles. What it
still needs is in [future.md](future.md#darwin-layer); the notes on it
are in [reference/wow](../reference/wow/README.md).
