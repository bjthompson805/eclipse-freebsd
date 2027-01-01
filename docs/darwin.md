# The Darwin layer

arm64 macOS programs run natively on Eclipse FreeBSD: their own dyld and
libSystem talk to the FreeBSD kernel through Darwin's system-call ABI.
There is no Linux compatibility layer, no user-space kernel server and no
virtual machine. The programs run against one of two userlands, Darling
and Apple (see [Darling and Apple](#darling-and-apple)).

## How it fits together

| Layer | Where | What it does |
|---|---|---|
| `mach.ko` | `freebsd/src/sys/compat/mach`, `sys/sys/mach`, `sys/modules/mach` | Mach IPC: ports, rights, messages, port sets, tasks and threads, the clock service and semaphores. From NextBSD (CMU/OSF Mach by way of NextBSD and ravynOS), made unloadable and extended for Darwin processes |
| `darwin.ko` | `freebsd/src/sys/compat/darwin`, `sys/modules/darwin` | The Mach-O image activator (thin and universal, arm64 and arm64e), Darwin's arm64 syscall ABI (`svc #0x80`, the number in x16, BSD calls ≥ 0, Mach traps < 0), Darwin errno, the commpage, the Darling root (`/compat/darling`) as the root Darwin programs see, the kernel side of libpthread (`bsdthread_*`, `ulock`, psynch, workqueues, `kevent_qos`), signals and Mach exceptions, and translations where structures differ (termios, statfs, sockets, sysctl) |
| Kernel hooks | `sys/arm64/arm64/trap.c`, `sys/kern/kern_event.c`, `sys/arm64/conf/GENERIC-MACH` | The `svc` immediate check, `EVFILT_MACHPORT`, `SV_ABI_DARWIN` |
| Darling's userland (Apple's open source) | `darwin/darling` | dyld, libSystem, Libc, libmalloc, libdispatch, objc4, CoreFoundation, launchd, built by Darling's build system with `DARLING_NATIVE_KERNEL` |
| Frameworks | `darwin/darling` | Foundation, AppKit (Cocotron, with windows and input through any Wayland compositor; tested on Hyprland), CoreAudio (through PulseAudio), IOKit, Security (keychain, TLS), CFNetwork, ImageIO |
| Host libraries | built by `darling/src/native/macho/build-native-libs.sh` | Wayland, X11, cairo, freetype, fontconfig, PulseAudio, ffmpeg and others, built from their sources as Mach-O dylibs in `/compat/darling/usr/lib/native` |
| Metal | `darwin/darling/src/external/metal`, `graphics/mesa/src/aurora/metal`, `graphics/mesa/src/compiler/air` | Darling's Metal.framework over Indium on AGX: Apple's shader IR (AIR, LLVM bitcode in `.metallib` files) goes through `air2nir` into NIR, then Mesa's AGX compiler; commands go to `agxdrm` like the Vulkan driver's |
| OpenGL | `darwin/metal/mesa-darwin-gl.sh` | Mesa's aurora GL driver and EGL as Mach-O, under Darling's OpenGL.framework |

## Darling and Apple

Three names:

- **darwin**: the whole layer: `mach.ko`, `darwin.ko`, the `darwin`
  service, and both userlands below.
- **darling**: Darling's userland, in `/compat/darling`. Enough for most macOS
  programs, and what apple needs to show its windows.
- **apple**: Apple's own userland, in `/compat/apple`. Optional.

| | Darling | Apple |
|---|---|---|
| Root | `/compat/darling` | `/compat/apple` |
| What it is | Built here from source (`darwin/build.sh`): Apple's open-source pieces (dyld, libSystem, CoreFoundation, launchd) and Darling's reimplementations of the closed frameworks (Foundation, AppKit, Metal over AGX) | Apple's own binaries: the real dyld and the arm64e dyld shared cache (WebKit, AppKit, SkyLight, Foundation), with Apple's command-line tools and daemons |
| Comes from | This repository | The machine's own macOS, copied onto the transfer partition in macOS (`macos-system/`, by `fetch-firmware-macos-metal.sh`) |
| Ships | Yes | No: Apple's binaries can't be redistributed, so each machine makes its own |
| ABI | arm64 | arm64e (pointer authentication) |
| How programs reach it | `compat.darwin.darling_root`: absolute paths look there first, then in `/` (as the Linuxulator's `/compat/linux`) | The jail its launchd runs in (`sudo jexec apple /usr/bin/sw_vers`), or a chroot while that jail's firmlinks are mounted (`sudo chroot -u $USER /compat/apple /usr/bin/sw_vers`) |
| launchd | Darling's, started by the `darwin` service | Boots and starts services, not yet usable (see [future.md](future.md)). Apple's launchd runs only as process 1 and as root, so it runs as root in a FreeBSD jail on `/compat/apple`, which the `darwin` service starts with `darwin_apple_enable="YES"` (or `service darwin apple_start`): the jail devfs ruleset plus darwin.ko's `/dev/fsevents`, with the jail's `/dev/console` a log file, `private/var/log/console.log`, instead of the real console; `allow.set_hostname`; `allow.chflags`, as macOS's root sets system flags (dirhelper makes `/var/folders/zz` no-unlink); the firmlinks mounted; a guard that closes macOS when memory runs low ([below](#when-memory-runs-low)); and the host's network mirrored into configd, since the jail shares the host's stack and can neither run DHCP nor set addresses: IPv4 and IPv6 off on configd's network services (Apple's `networksetup`, so `ipconfigd` leaves the interfaces alone), the host's addresses, default router and `resolv.conf` as their state (Apple's `scutil`), again whenever they change or configd restarts (IPv6 isn't mirrored yet). Inside the Apple root `darwin.ko` makes the process that execs `/sbin/launchd` process 1 (`compat.darwin.apple_launchd` gives its real ID) |
| IOKit | Darling's `iokitd`, which Darling's IOKitUser reaches by its own protocol | `mach.ko`'s, in the kernel as on macOS: xnu's IOKit MIG interface (subsystem 2800, server generated from xnu's `device.defs`) behind `host_get_io_main`, and an I/O Registry `darwin.ko` builds for this Mac (platform expert, IOResources, the power plane's IOPMrootDomain, IONetworkStack, and a controller and IOEthernetInterface for each of the host's Ethernet interfaces, kept as they come and go, so configd names them and makes its network services; IOHIDSystem, with the event globals WindowServer maps; IOTimeSyncFamily's services, which clocksyncd waits for). No drivers: properties, paths, matching, iterators and user clients, and Apple's `ioreg` lists it. darwin.ko can give an entry a user client (`iokit_entry_set_userclient`): methods, async methods and memory mapped into the caller go to it; the time-sync ones are stubs that log each new call |
| NECP (network path evaluation) | none | `darwin.ko`'s clients (`necp_open`, `necp_client_action`, `necp_match_policy`), so Network.framework (and mDNSResponder, CFNetwork) can tell whether and where a connection goes: each client's result is FreeBSD's routing table's answer (interface, satisfied, IPv4/IPv6, local/direct, gateway, MTU), worked out again when addresses, links, interfaces or routes change, the fd readable while one is unread; interface details. Socket flows: `ADD_FLOW`, sockets tied by `SO_NECP_CLIENTUUID` and assigned when they connect (`connectx` too), and Darwin's `EVFILT_SOCK` (the kernel's `EVFILT_DARWINSOCK` slot) for connected/closed events. No policies (`necp_session_*`), agents or Skywalk yet. With it Apple's mDNSResponder resolves names and NSURLSession fetches HTTPS pages (`nscurl https://www.apple.com/`) in the Apple root |
| What runs | Everything else in this document | So far Apple's shell tools (`ls`, `find`, `date`) and CoreFoundation tools (`sw_vers`, `plutil`) |

The two can't be mixed: each has its own dyld, libSystem and frameworks at
the same paths. Darling can't run Safari: Apple's closed frameworks need
Apple's exact libSystem, objc runtime and shared cache, which Darling
reimplements only in part. Apple can't replace Darling: it can't ship, and
Apple's Metal drives Apple's GPU kernel driver, which doesn't exist here
(Darling's Metal goes through `agxdrm`).

Each jail is also its own Mach host (`mach.ko`'s `kern/ipc_host.c`). FreeBSD
and unjailed processes share one host, whose `HOST_BOOTSTRAP_PORT` is the
Darling launchd's; a jail has its own special ports and host exception
ports, and its root gets its own `host_priv` (as xnu gives root
`host_priv`). So the Apple launchd can run as root in its jail without
reaching the Darling side, and a program in the Apple root without a
bootstrap port of its own finds its jail's, never Darling's. `hostjail.sh`
in `darwin/tests` checks both sides.

The Apple root's arm64e programs share one copy of the dyld shared cache,
as on a Mac (`darwin.ko`'s `darwin_shared_region.c`, xnu's shared region).
The first program's dyld hands the cache files to the kernel, which slides
them once: the pages that hold pointers get a slid copy (about 420 MB for
macOS 27's cache), signed with the region's pointer-authentication keys;
the rest stay the files' pages. Every arm64e program there gets those keys
and maps the region, at about 2 MB a process instead of the 80 MB each
took mapping the cache itself. Set `compat.darwin.shared_region_drop` after
replacing the cache on disk.

The Apple root is the Mac's installed macOS 27.2.1 (26B131) system. In
macOS, `tools/fetch-firmware-macos-metal.sh --macos` (see "Setting
it up") writes it as tarballs to the transfer
partition, the FAT32 partition both systems mount (`/System`, `/usr`
without `/usr/local`, `/bin`, `/sbin`, the OS and App cryptexes with the
dyld shared cache, WebKit and Safari, and `Safari.app`). In FreeBSD,
`darwin/apple/mkroot.sh` (run by `darwin/install.sh`) builds
`/compat/apple` from them, laid out as the Mac's volumes: the system at the root, the
cryptexes under `System/Volumes/Preboot/Cryptexes`, and the Data volume,
`System/Volumes/Data`, made from `System/Library/Templates/Data` as
macOS's installer makes a new one. macOS's firmlinks (its
`usr/share/firmlinks`: `/Library`, `/private`, `/Applications`, ...) are
empty directories there, and the `darwin` service nullfs-mounts the
Data volume's directories on them when it starts the Apple jail, so their
paths and `..` behave as on a Mac. The one file mkroot.sh adds that the
Mac doesn't have is a do-nothing `mount_zfs` (launchd's mount boot task
runs the root file system's mount helper, and the root is on ZFS).
Everything else in the root is made by Apple's own programs as they run. The recovery image's BaseSystem was the first Apple root; launchd
boots that one as a recovery environment, and it lacks Safari's
frameworks, so it was replaced.

Constants and structure layouts come from Apple's sources (xnu, dyld, Libc,
libpthread, from apple-oss-distributions or Darling's copies), the macOS
SDK, or measurements on real macOS, never from guesses. Where the port had
to choose (for example, refusing an unknown sysctl rather than passing it
through), the code says so.

## Setting it up

Installed systems need no checkout of this repository: the programs come
from the package repository, and two commands set them up. Both explain what
they do, check everything before they change anything, and can be run again
(they only do what is missing).

```sh
sudo eclipse-setup-darling
```

installs Darling (`eclipse-darling`, about 100 MB to download), turns on the
`darwin` service for you, and offers to install Apple's Metal compiler from
the transfer partition. That compiler is optional: only programs that compile
Metal shaders while they run (mostly games and 3D programs) need it. It comes
from Xcode in your own macOS, because it can't be redistributed. It must be the
Xcode of the stub's macOS version (27.2 for 27.2.1); the script that copies the
compiler says how to install it.

```sh
sudo eclipse-setup-apple-desktop TRANSFER
```

sets up the Apple desktop, which is optional and separate: macOS's own
desktop and apps, from this Mac's macOS on the transfer partition
(`TRANSFER` is that partition's name). It installs `eclipse-apple-desktop`,
and Darling if it's missing, and makes `/compat/apple`. **It needs FreeBSD on
ZFS**, because each of macOS's volumes becomes a dataset; Darling works on UFS too.
Then `apple-desktop` opens the desktop, and `apple-open Safari` one app;
`apple-open -l` lists the apps, and the beginning of a name is enough
(`apple-open calc`).

The setup also makes your macOS user (if the kernel was updated too, the first
`apple-desktop` after the restart does). While `apple-desktop` and `apple-open`
wait, they say what for; if macOS doesn't come up, they stop it and say why,
in a notification when there is no terminal. The details are in
`/var/log/messages`, `/var/log/apple-user.log` (making the user),
`/var/log/apple-launchd.log` (macOS) and `/var/log/darwin-display-host.log` (the display).

macOS's programs play HEVC, H.264, VP9 and AV1 videos with the Mac's video decoder:
VideoToolbox takes itself for a virtual machine's and sends the frames to its
host, which is `darwin-video-host`, a FreeBSD program that decodes them with FFmpeg
and VA-API (`darwin/pvvideo`; `darwin.ko` passes the messages). `apple-open`
starts it before macOS, as your user; its log is `/var/log/darwin-video-host.log`.
Without it, and for other formats, macOS decodes on the CPU. AV1 with film
grain is decoded by `darwin-video-host`, on the CPU: the decoder doesn't add the
grain. macOS gives VP9 only to programs that ask for it
(`VTRegisterSupplementalVideoDecoderIfAvailable`), which QuickTime Player
doesn't. `darwin/pvvideo/decodetest.sh` tries the decoding without macOS.

Signing in to iCloud needs Apple's FairPlay driver: macOS's identity service
(`adid`) asks it when it sets up this Mac's identity with Apple.
`darwin-fairplay-host`, a FreeBSD program (`darwin/fairplay`), runs that driver,
unchanged, as an ordinary process with no files, network or root, and
`darwin.ko` passes `adid`'s calls to it, no other program's. `apple-open` starts
it before macOS; its log is `/var/log/darwin-fairplay-host.log`. The driver can't
be redistributed, so it comes from the Mac's own macOS: it exists only inside
the kernel, which `fetch-firmware-macos-metal.sh` copies (`macos-system/kernel.gz`)
and `mkroot.sh` takes the driver out of, into `/var/db/darwin-fairplay`, by the
kernel's own tables and symbols. `darwin-fairplay-host -t /var/db/darwin-fairplay`
tries it without macOS.

If the transfer partition doesn't have what a command needs, it copies
`fetch-firmware-macos-metal.sh` onto the partition and says what to run in
macOS. With `darwin_enable="YES"` set by hand and no Darling, a message at
login says how to install it.

`pkg delete eclipse-darling` stops the service and removes Darling. The Metal
compiler and what programs saved stay in `/compat/darling`.

## Building it from source

This is for developing the layer; `tools/pkg/darling.sh` makes the packages
from the same build.

Both roots are made by scripts, from this repository and one per-machine
input: the transfer partition, the FAT32 partition that macOS and FreeBSD
both mount, labeled `TRANSFER` as [install.md](install.md) names it (the
scripts take any label). It carries what only that Mac has: its stub's
macOS, for the Apple root (a
[supported version](install.md#supported-macos-versions), the one
`darwin.ko` reports), and, if the Xcode of that version is
installed, Apple's Metal compiler, which the Darling root runs for
`newLibraryWithSource:` (programs that ship compiled `.metallib` files
don't need it). A fresh install is two steps:

1. In FreeBSD (after `tools/setup-host.sh`), as the user who will run
   Darling, give the transfer partition (its device, FAT label or mount
   point) to the installer:

   ```sh
   sh darwin/setup.sh TRANSFER
   ```

   The first time, it finds the partition unprepared, copies the macOS
   script onto it and stops, saying what to run in macOS.
2. In macOS, run that script from the partition (about 15 GB copied from
   the stub, which it mounts read-only; it changes nothing on macOS), then
   boot FreeBSD and run `darwin/setup.sh` again:

   ```sh
   sudo sh /Volumes/TRANSFER/fetch-firmware-macos-metal.sh --macos --metal
   ```

`darwin/setup.sh` then builds everything natively on the Mac, against an
installed kernel with `mach.ko` and `darwin.ko` (both build with the
kernel), in the order the pieces need: Mesa's host tools
(`graphics/build-mesa.sh host`), Darling's command-line component
(`darwin/build.sh cli`), installed at once because the host libraries link
against an installed Darling root, then the host libraries, Mesa for Darwin
and the GUI frameworks (`darwin/build.sh native mesa gui`), and last
`darwin/install.sh TRANSFER`: the Darling root (`/compat/darling`) with
Apple's Metal compiler in it, the Apple root (`/compat/apple`, unless it's
there already) and the `darwin` service. Each stage is quick when it's up
to date, so running `darwin/setup.sh` again updates an install. Start
Darling with `sudo service darwin start`; the Apple root's jail is optional
(`sudo sysrc darwin_apple_enable=YES; sudo service darwin apple_start`).

`darwin/install.sh -r TRANSFER` installs only the Darling root, into
`$DARLING_ROOT`: with `DARLING_ROOT` set to a scratch directory, a fresh
root can be compared with `/compat/darling`.

`darwin/install.sh` also installs the `darwin` service, which at boot loads
`mach.ko` and `darwin.ko`, prepares the Security daemon's directories, and
starts Darling's launchd for `darwin_user`: launchd starts as root only to
publish its bootstrap port as the system-wide one, then runs as that user,
and so does every job it starts. `memberd` is disabled in launchd's
overrides: it must run as root and would respawn forever.

Apple's Metal compiler is not part of Darling:
`tools/fetch-firmware-macos-metal.sh --metal` copies it from Xcode in
macOS, and `darwin/install.sh` unpacks it into
`/compat/darling/Library/Developer/Toolchains/Metal.xctoolchain`, where
Darling's Metal.framework runs it.

*Note:* the stages were run in this order into an empty scratch root
(2026-12-14, about 17 minutes) and the result compared with the reference
Mac's `/compat/darling`: its files all come from the build, but for the
Metal compiler (now installed from the transfer partition) and what
Darling's daemons make as they run. Darwin programs the build runs still
used the installed `/compat/darling` (darwin.ko's root), so building on a
machine with no Darling root at all hasn't been tried yet. Installing the
package on one has, in a jail (2026-12-28): launchd and its services start.

## Running programs

```sh
/compat/darling/usr/bin/plconvert ...         # any arm64 Mach-O program
"./Some App.app/Contents/MacOS/Some App"      # an app bundle's executable
```

`sysctl compat.darwin.debug=1` logs every call `darwin.ko` does not
implement yet, and every sysctl name it does not translate. `darwin/launchd.sh`
starts Darling's launchd by hand when the service is not installed.

The service mounts the host's `/tmp` on the Darling root's (nullfs), so
Darwin programs and the FreeBSD programs they run share it. It also links
`/private` to the Darling root's, unless something else is there, so
FreeBSD programs find the `/private/tmp/...` names Darwin programs use. Unmount
`/compat/darling/private/tmp` before deleting a Darling root: `rm -r` would
empty the host's `/tmp`.

## When memory runs low

macOS shares this Mac's memory with FreeBSD. If too little is left, macOS is
closed, so that the whole computer doesn't freeze:

1. **Warning:** a notification tells you that memory is getting low.
2. **Closing:** if it drops further, every macOS app is asked to save and
   quit, the same as choosing Shut Down in the Apple menu. Apps that save
   automatically keep unsaved work for next time; others may ask you what to
   do.
3. **After 60 seconds** macOS closes even if an app hasn't answered, and
   anything still unsaved is lost.

If memory drops very fast, macOS is closed at once, without step 2. The limits
are `darwin_apple_minfree` (MB) and `darwin_apple_maxproc` (processes) in
`/etc/rc.conf`.

To keep memory free, what macOS doesn't use leaves it:

- **Program data** goes to swap: once shortly after macOS starts, as most of
  its 500 processes are only needed then, and later whatever wasn't used for
  10 minutes. This needs a swap partition; without one the data stays in
  memory.
- **The shared cache**, the code all macOS programs share, needs no swap: parts
  unused for 10 minutes are dropped, and read from disk again when needed.

`sysctl compat.darwin.idle_secs` is the 10 minutes, in seconds; 0 turns both
off.

## Identity

In the Apple root, `darwin.ko` reports the version of the macOS that is in it:
the `darwin` service reads it from that macOS's own files at each start
(`sysctl compat.darwin.macos`). Darling's programs are told Darwin 27.2.0,
macOS 27.2.1 (26B131). Both get the hardware identity of
the Mac (`Mac17,4`, `J815AP`). Page size, timebase, CPU count and memory
are FreeBSD's real values. Every value and its source is in
[darwin/identity/README.md](../darwin/identity/README.md).

## Tests

`darwin/tests` holds one test program per area; each prints its checks and
a pass count. On the reference Mac every test passes:

| Area | Tests |
|---|---|
| Mach IPC, threads, signals | `semtest` 41, `thrtest` 13, `sigtest` 10, `psynchtest` 7, `porttest` 60, `memtest` 22, `thractest` 25, `exctest` 10, `timertest` 18, `psemtest` 19 |
| libdispatch, kqueue | `disptest` 7, `kqdeftest` 18, `kqporttest` 21, `kqusertest` 13, `kqwltest` 31 |
| System calls | `sysctltest` 35, `ioctltest` 33, `fstest` 37, `threadcwdtest` 17, `proctest` 49, `socktest` 56, `spawntest` 15, `procinfotest` 31, `mactest` 31, `attrtest` 28, `galtest` 49, `bulktest` 19, `hosttest` 3 + 10 in a jail (`hostjail.sh`), `audittest` 9 (14 as root), `shmtest` 10, `sptest` 10, `madvtest` 15, `mstest` 30 (as root), `guardtest` 18, `iokittest` 41 (mach.ko's IOKit), `witest` 14 (work intervals), `necptest` 29 |
| Foundation, networking | `foundtest` 10, `wltest` 13, `tlstest` 33, `httpstest` 3, `cstest` 20 |
| GUI, input, audio, images | `guitest` 4, `inputtest` 7, `audiotest` 6, `imgtest` 7 |
| Metal | `mtltest` 136 (compute, render, textures and views, indirect draws, indirect command buffers, scratch), `imageblocktest` 22, in macOS 23 (Apple's kernels with imageblocks and arrays of textures), `kerneltest` 15 (threadgroup arguments, read_write textures, grids that cut threadgroups, indirect dispatches) |

Build a C test with `sh semtest.sh <name>`; the Objective-C ones have their
own `<name>.sh`, the Metal ones `sh mtltest.sh <name>`. `dyldrun.sh ./<program>` rebuilds and reloads `mach.ko` and
`darwin.ko`, runs the program under a DTrace fault probe, and prints what it
hit by name. `constprobe.sh` and `abiprobe.c` compare Darwin's and
FreeBSD's constants and layouts. `mtltest` needs the compiled
`.metallib` files from `darwin/metal/test` in `obj/metal-run` (or
`$METAL_RUN_DIR`).

## Status

World of Warcraft's macOS client (WoW: Forever, universal x86_64 and arm64)
was the program that drove the work, and it now starts, compiles its
roughly 600 pipelines (cached on disk after the first start), opens its
window, plays its intro cinematic with sound and subtitles, and shows its
login screen (2026-12-27; logging in is not tested yet). What it
still needs is in [future.md](future.md#darwin-layer); the notes on it
are in [reference/wow](../reference/wow/README.md).
