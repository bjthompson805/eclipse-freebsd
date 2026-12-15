# Installing Eclipse FreeBSD

This takes the Mac from macOS alone to FreeBSD booting from its SSD next to
macOS. macOS stays installed and remains the default way back.

It is the path the reference Mac took. The scripts were made general when
this repository was put together (the originals assumed one machine's
paths, disk and network), and some steps that were done by hand then are
scripts now. Each script below was checked by building with it on the
reference Mac, except where this guide says otherwise; the install as a
whole has not yet been repeated from scratch on a second Mac. These parts
are new and have not run end to end:

- `tools/hv/setup-hv.sh` (the hypervisor workflow's trees were made by hand)
- the UUID check in the installers (the reference install checked the
  disk's serial number and exact layout)
- `boot/mkimage.sh` (it rebuilds the installed boot object from its recorded
  recipe; the U-Boot command it embeds was read back from the running Mac)
- `tools/build/install-kernel.sh`, `graphics/install-mesa.sh` and
  `darwin/install.sh` (the reference Mac was updated by hand)

## What you need

- An **M5 MacBook Air** (Mac17,4, J815). Other M5 Macs need their own device
  tree and firmware values; see [porting.md](porting.md).
- A **second computer running FreeBSD** (amd64 or arm64), the *host*. It
  builds everything and drives the Mac over USB until FreeBSD runs on the SSD.
- A **USB-C cable** between them. The Mac's m1n1 shows up on the host as
  `/dev/cuaU0` (its proxy) and `/dev/cuaU1` (the hypervisor's console).
- A **Wi-Fi network** with WPA2-PSK.
- About **100 GB** of free space on the Mac: a macOS stub (the reference Mac
  gives it 56 GB) and the FreeBSD pool (174 GB on the reference Mac).

## 1. Prepare the host

```sh
git clone <url> eclipse-freebsd && cd eclipse-freebsd
sh tools/setup-host.sh          # packages, rustup, the proxy's Python, umodem
cp local.env.example local.env  # then fill it in as you go
```

Log out and back in if the script added you to `dialer`.

## 2. Partition the Mac (in macOS)

Apple silicon boots only from macOS installs that iBoot knows, so FreeBSD
gets a minimal macOS install of its own, the *stub*, whose boot object is
then replaced by m1n1.

1. In **Disk Utility**, select the internal disk's container and use
   **Partition** to add:
   - an **APFS** partition for the stub (the reference Mac calls it
     "MacOS Stub");
   - an **APFS** partition that will become the FreeBSD pool (it stays APFS
     until the installer converts it);
   - optionally, a small **FAT32** partition both systems can read, handy
     for moving files (the reference Mac has one).
2. **Install macOS into the stub partition** from Recovery (hold the power
   button at start-up, then Options, then Reinstall macOS, choosing the stub
   volume). The reference Mac's stub runs macOS 27.2.1; the Darwin layer
   reports that version to macOS programs (see
   [darwin.md](darwin.md#identity)). Finish its setup with an administrator
   account.
3. Note the **FreeBSD partition's GPT UUID**: in Terminal,
   `diskutil info <that partition>` shows it as "Disk / Partition UUID".
   Put it in `local.env` as `TARGET_UUID`. The installer will write nothing
   to any other partition.
4. Collect the **firmware** for this Mac as described in
   [tools/firmware/README.md](../tools/firmware/README.md), into
   `dl/firmware/apple/` on the host.

## 3. Install m1n1 as the stub's boot object

Build m1n1 on the host. With no payload appended it starts its USB proxy and
waits for the host:

```sh
sh boot/build-m1n1.sh          # → boot/m1n1/build/m1n1.bin
```

Copy `m1n1.bin` somewhere Recovery can read it: the stub's volume, the FAT32
partition, a USB stick, or over the network (Recovery's Terminal has
`curl`; on the host, `python3 -m http.server` in the build directory).

Then, in Recovery (hold the power button, Options):

1. **Startup Security Utility**: select the stub, choose **Reduced Security**.
2. **Terminal**:

   ```sh
   kmutil configure-boot -c /path/to/m1n1.bin --raw --entry-point 2048 \
       --lowest-virtual-address 0 -v "/Volumes/MacOS Stub"
   ```

   `-v` names the stub's volume as Recovery mounts it.

Keep this `m1n1.bin`: installing it again the same way is how you get back
to a plain proxy if a later boot object fails.

Choose the stub at start-up (hold the power button and pick it, or set it in
Startup Disk). The Mac shows the m1n1 logo, and on the host
`/dev/cuaU0` appears. Check the link:

```sh
ROOT=$PWD; . tools/env.sh       # the snippets below assume this, in the repository
(cd boot/m1n1/proxyclient && $PY -c 'from m1n1.setup import *')
```

## 4. Build FreeBSD (on the host)

```sh
sh boot/build-uboot.sh              # U-Boot, normal variant
sh boot/build-dtb.sh                # the J815 device trees and overlays
MODULES=1 sh tools/build/kbuild.sh  # the kernel and its modules
sh tools/build/drmkbuild.sh         # display and GPU drivers
sh tools/build/world.sh             # FreeBSD's userland (a few hours on a fast amd64 host)
```

A cross host (amd64) first needs FreeBSD's cross toolchain:
`cd freebsd/src && make kernel-toolchain TARGET=arm64 TARGET_ARCH=aarch64
MAKEOBJDIRPREFIX=$PWD/../../obj` (world.sh builds its own).
See [building.md](building.md) for what each script produces.

## 5. Install FreeBSD onto the SSD

The installer is a RAM root that the host boots on the Mac under m1n1's
hypervisor, with the kernel you just built. Set up the hypervisor workflow
once:

```sh
sh tools/hv/setup-hv.sh     # FreeBSD's arm64 release sets, the FAT boot tree, the RAM root
sh tools/hv/mfs-extras.sh
sh tools/hv/mkmfs.sh
```

Then build and boot the ZFS installer. It converts the FreeBSD partition to
`freebsd-zfs`, creates the pool `zroot` (`zroot/ROOT/default` as `/`, plus
`zroot/home` and `zroot/var`), installs the world, the kernel, the modules,
the DRM modules, your firmware and the device-tree overlays, verifies every
file against an mtree digest after re-importing the pool, and reboots:

```sh
. ./local.env
TARGET_UUID=$TARGET_UUID sh tools/hv/mk-zfs-install-mfs.sh obj/zfs-install.mfsroot.gz
BOOT_MFSROOT=obj/zfs-install.mfsroot.gz BOOT_DISK_SIZE=600m HV_WDT_ALARM=120 \
    GUEST_SECS=900 sh tools/hv/run.sh
```

The Mac must be at m1n1's proxy (the stub selected) for every `run.sh`. The
console output is printed and kept in `obj/logs/`; the installer ends with
`=== ZFS install: done ===`.

Next, the first packages and the system configuration. The package batches
are RAM roots too; the first one also creates your user (with your SSH key),
sets the M5 loader settings (`system/loader.conf`), the Wi-Fi network, and
installs the `n1w0` and `darwin` services:

```sh
pkg -o ABI=FreeBSD:15:aarch64 fetch -d -y -o dl/pkgs pkg sudo
TARGET_UUID=$TARGET_UUID CONFIG_SH=tools/hv/zroot-config.sh \
    sh tools/hv/mk-pkg-install-mfs.sh dl/pkgs/All obj/pkgs
for m in obj/pkgs/pkgs-*.mfsroot.gz; do
    BOOT_MFSROOT=$m BOOT_DISK_SIZE=600m HV_WDT_ALARM=120 GUEST_SECS=900 sh tools/hv/run.sh
done
```

`WIFI_SSID` and `WIFI_PMK` in `local.env` set the network
(`tools/wifi-pmk.sh SSID` prints the key; the passphrase itself is never
stored). The reference Mac installed its whole desktop package set (281
packages) this way, in several batches; with Wi-Fi working, packages can
also come later with `pkg install` on the Mac.

## 6. Install the boot object

The boot object that replaces the plain m1n1 carries everything up to
FreeBSD's loader, which then reads the kernel and modules from `zroot`:

```sh
sh boot/mkimage.sh   # → obj/boot/eclipse-boot.bin
```

Its `loader.efi` must be built from this tree (see
[boot.md](boot.md#the-freebsd-loader)): on the Mac, `mkimage.sh` builds it;
on a cross host it takes `obj/world/boot/loader.efi` from `world.sh`.

See [boot.md](boot.md) for what is inside and why.

Test it before installing it: with the Mac at the proxy,

```sh
cd boot/m1n1/proxyclient && $PY tools/chainload.py -r ../../../obj/boot/eclipse-boot.bin
```

FreeBSD should boot from the SSD and join Wi-Fi. Then install it from
Recovery exactly as in step 3, with `eclipse-boot.bin` in place of
`m1n1.bin`.

Its m1n1 still opens a 5-second USB proxy window at every power-on, so the
host can always take over with the cable connected. Without the cable, the
Mac boots straight into FreeBSD.

## 7. First boot

Log in over SSH (`ssh you@<the Mac's address>`) or at the console, set a
password with `passwd`, and continue on the Mac itself, which from now on
builds everything natively:

1. Clone this repository on the Mac.
2. The patched libdrm and libinput, which any desktop needs:
   `sh freebsd/ports/build.sh graphics/libdrm x11/libinput`.
3. A desktop of your choice. It needs to be a Wayland compositor for macOS
   programs' windows, and it needs the M5 display workarounds described in
   the [README](../README.md#the-desktop). Hyprland, the tested one, has
   them in this repository: `sudo pkg install hyprland`, then
   `sh freebsd/ports/build.sh x11-toolkits/aquamarine x11-wm/hyprland`.
4. Mesa with the M5's GPU drivers:
   `sh graphics/build-mesa.sh host && sh graphics/build-mesa.sh system &&
   sudo sh graphics/install-mesa.sh`.
5. The M5 settings in `rc.conf`: see `system/rc.conf.sample` (the display
   and GPU modules, audio, `powerd`).
6. Speaker protection: in `audio/speakersafetyd`, `make install-freebsd`,
   then `sysrc speakersafetyd_enable=YES`. The speakers stay quiet until it
   runs.
7. The Darwin layer: [darwin.md](darwin.md).

## Updating

On the Mac: rebuild with `tools/build/kbuild.sh` and `drmkbuild.sh`, then
`sudo sh tools/build/install-kernel.sh`. The boot object never needs to
change for a kernel update. To try a kernel without replacing the running
one, install it under another name (`INSTKERNNAME=kernel.test`) and pick it
at the loader prompt or with `nextboot -k kernel.test`.

## Getting back

- **macOS**: hold the power button at start-up and pick macOS.
- **A failed boot object**: install the saved `m1n1.bin` again from Recovery
  (step 3); the host can then chainload test images.
- **A failed kernel**: at the loader prompt, `boot kernel.old` (after
  `install-kernel.sh`), or `unload; load /boot/<other>/kernel; boot`.
