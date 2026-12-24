# Installing Eclipse FreeBSD

FreeBSD installs into a partition of its own next to macOS, which stays
installed and is the way back. Everything is in one download
(`tools/installer/mkrelease.sh` makes it); its `README.txt` is the
step-by-step guide:

1. **Partitions**, in macOS's Disk Utility: an APFS partition for the macOS
   stub, an APFS partition for FreeBSD and a FAT partition both systems
   read, the *transfer partition*. Install macOS into the stub from
   Recovery.
2. **Firmware**: copy the download to the transfer partition and run
   `sudo sh /Volumes/<it>/fetch-firmware-macos-metal.sh`. It only reads
   macOS and only writes to that partition: this Mac's firmware
   (`firmware/`, [tools/firmware/README.md](../tools/firmware/README.md)),
   and for running macOS apps later, a copy of macOS's system and Xcode's
   Metal compiler (`--help` lists the options to copy one at a time).
3. **Boot object**, in Recovery: Reduced Security for the stub, then

   ```sh
   kmutil configure-boot -c /Volumes/<it>/eclipse-boot.bin --raw \
       --entry-point 2048 --lowest-virtual-address 0 -v "/Volumes/MacOS Stub"
   ```

4. **Install**: start the stub and pick **Install Eclipse FreeBSD** in the
   boot menu ([boot.md](boot.md)).

The installer is FreeBSD's `bsdinstall` without its whole-disk modes
(`tools/installer/mkinstaller.sh`). It installs into one partition, with
ZFS or UFS, and offers only partitions that are safe to erase: an APFS
container with no macOS volumes, a FAT partition other than its own, or an
earlier FreeBSD install. It installs FreeBSD's own `base.txz` and this
repository's kernel, modules and M5 settings, makes the firmware from
`firmware/` (`eclipse-firmware`), and asks for the Wi-Fi network. The
Darwin layer's modules and service come installed but off.

The install also knows this system's own package repository
(`/usr/local/etc/pkg/repos/eclipse.conf`): the packages it patches for the
M5, which are libdrm, libinput, Mesa (with the GPU's OpenGL and Vulkan
drivers) and Hyprland. pkg prefers them to FreeBSD's packages of
the same names and takes everything else from FreeBSD, so they come with
whatever needs them and nothing is installed that was not asked for.
`pkg upgrade` updates them along with the rest.

## Afterwards

- A desktop: install a Wayland compositor with pkg; Hyprland is the tested
  one (`pkg install hyprland`, see the [README](../README.md#the-desktop)).
  The GPU drivers come with it.
- Speaker protection: `make install-freebsd` in `audio/speakersafetyd`,
  then `sysrc speakersafetyd_enable=YES`.
- The Darwin layer: [darwin.md](darwin.md).
- Kernel updates: `tools/build/kbuild.sh`, `drmkbuild.sh`, then
  `sudo sh tools/build/install-kernel.sh`. The boot object never changes for
  a kernel update. See [building.md](building.md).

## Getting back

- **macOS**: hold the power button at start-up and pick macOS.
- **A failed boot object**: install an earlier one from Recovery, as in
  step 3.
- **A failed kernel**: at the loader prompt, `boot kernel.old`.
