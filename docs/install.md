# Installing Eclipse FreeBSD

FreeBSD installs into a partition of its own next to macOS, which stays
installed and is the way back. Everything is in one download
(`tools/installer/mkrelease.sh` makes it); its `README.txt` is the
step-by-step guide:

1. **Partitions**, made in macOS's Disk Utility (Eclipse Partitions, the live
   system's partition manager, does not make APFS ones): an APFS partition
   for the macOS stub, an APFS partition for FreeBSD and a FAT partition
   both systems read, the *transfer partition*. Install a
   [supported macOS](#supported-macos-versions) into the stub with Apple's
   installer from the main macOS:

   ```sh
   softwareupdate --list-full-installers
   softwareupdate --fetch-full-installer --full-installer-version 27.2.1
   ```

   then open the "Install macOS" app it adds and pick the stub. Recovery's
   Reinstall macOS installs whichever version it offers instead, often one
   that is not supported yet.
2. **Firmware**: copy the download to the transfer partition and run
   `sudo sh /Volumes/<it>/fetch-firmware-macos-metal.sh`. It copies from
   the stub (mounted read-only), not from the macOS it runs in, and stops if
   the stub's version is not on the [list](#supported-macos-versions). It
   only reads macOS and only writes to that partition: this Mac's firmware
   (`firmware/`, [tools/firmware/README.md](../tools/firmware/README.md)),
   and for running macOS apps later, a copy of macOS's system and Xcode's
   Metal compiler (it asks about each copy; `--help` lists options that
   choose instead). The compiler is optional, and comes from Xcode in the
   macOS the script runs in, which must be the Xcode of the stub's version
   (27.2 for macOS 27.2.1); if it isn't installed, the script says how to
   install it.
3. **Boot object**, in Recovery: Reduced Security for the stub, then

   ```sh
   kmutil configure-boot -c /Volumes/<it>/eclipse-boot.bin --raw \
       --entry-point 2048 --lowest-virtual-address 0 -v "/Volumes/MacOS Stub"
   ```

4. **Install**: start the stub and pick **Install or recover Eclipse
   FreeBSD** in the boot menu ([boot.md](boot.md)).

That entry starts the live system (`tools/installer/mkinstaller.sh`): the
same release, from `eclipse-installer.img` on the transfer partition,
read-only, with what it changes kept in memory. At its first start it adds
the Mac's firmware from `firmware/` to the image's boot slice. Its recovery
user logs in by itself into Hyprland with eclipse-shell, set up by
eclipse-shell's own `install.sh --image`, with Chromium, foot, Nautilus and
[Eclipse Partitions](https://github.com/bjthompson805/eclipse-partitions), a
partition manager that never changes macOS's partitions.

The graphical installer (`src/eclipse-installer`) opens with the desktop.
It asks what FreeBSD's text installer asks, each preset to its default
(partition and file system, accounts and adduser's options, keyboard, time
zone, services, security hardening, Wi-Fi), then installs through
bsdinstall's own steps with those answers (`bsdinstall eclipseinstall`).
It installs into one partition, with ZFS or UFS, and offers only
partitions that are safe to erase: an APFS container with no macOS
volumes, a FAT partition other than its own, or an earlier FreeBSD install
(`targetpart`). It installs FreeBSD's own `base.txz` and this repository's
kernel, modules and M5 settings, and the firmware (`eclipse-firmware`).
The Darwin layer's modules and service come installed but off. Nothing
beyond FreeBSD is installed unless asked: its Apps page offers eclipse-shell
(cloned into the user's home, set up at the first login with
`install-eclipse-shell`) and Eclipse Partitions.

When graphics don't start, the live system says so and offers the text
installer, `bsdinstall` without its whole-disk modes, which installs the
same system without the optional apps.

The install also knows this system's own package repository
(`/usr/local/etc/pkg/repos/eclipse.conf`): the packages it patches for the
M5, which are libdrm, libinput, Mesa (with the GPU's OpenGL and Vulkan
drivers) and Hyprland. pkg prefers them to FreeBSD's packages of
the same names and takes everything else from FreeBSD, so they come with
whatever needs them and nothing is installed that was not asked for.
`pkg upgrade` updates them along with the rest.

## Updating

`sudo eclipse-update` brings the whole system up to date: the kernel and M5
settings from this system's package repository, FreeBSD's base system from
FreeBSD's own packages, and the installed ports. Nothing is compiled. Run it
once after installing (the first run makes the base system pkg's, and merges
your changes in `/etc`) and for each new FreeBSD release; in between,
`sudo pkg upgrade` is enough. Restart afterwards.

A system installed before `eclipse-update` existed gets it, with the new
kernel, from `sudo pkg install eclipse-system`.

Do not use `freebsd-update` or `pkgbasify` on this system: both can install
FreeBSD's own kernel, which cannot start this Mac.

## Supported macOS versions

The stub's macOS version decides iBoot and the firmware it starts before
m1n1 (display, GPU, SSD, always-on processor, SMC; see [boot.md](boot.md)).
m1n1 and FreeBSD's drivers are written against particular versions of
that firmware, so the stub must run one of these. Each is tested, and each
is on `softwareupdate --list-full-installers` for this Mac:

| Version | Build |
|---|---|
| 27.2.1 | 26B131 |

The main macOS can be any version, and its updates leave the stub alone.
The stub never runs macOS once its boot object is installed, so it does not
update itself. `README.txt` carries the same list for each release.

## Afterwards

- A desktop: install a Wayland compositor with pkg; Hyprland is the tested
  one (`pkg install hyprland`, see the [README](../README.md#the-desktop)).
  The GPU drivers come with it.
- macOS apps: `sudo eclipse-setup-darling`. macOS's own desktop, on ZFS only:
  `sudo eclipse-setup-apple-desktop TRANSFER`. Both are optional and explain
  themselves; see [darwin.md](darwin.md#setting-it-up).
- The speakers need nothing: `speakersafetyd`, which protects them, is
  installed and on.
- DNS: with FreeBSD's local resolver on (`local_unbound`), names are looked
  up through the network's own DNS servers
  (`/var/unbound/conf.d/eclipse-forward.conf`).
- A kernel of your own: `tools/build/kbuild.sh`, `drmkbuild.sh`, then
  `sudo sh tools/build/install-kernel.sh`. It becomes `/boot/kernel.N` and
  starts by default; `/boot/kernel` stays the package's. `eclipse-update`
  makes `/boot/kernel` the default again. The boot object never changes for
  a kernel update. See [building.md](building.md).

## Getting back

- **macOS**: hold the power button at start-up and pick macOS.
- **A failed boot object**: install an earlier one from Recovery, as in
  step 3.
- **A failed kernel**: pick another in the loader's menu, or at its prompt,
  `boot kernel` (the package's) or `boot kernel.old`.
