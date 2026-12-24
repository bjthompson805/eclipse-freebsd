# The boot chain

```
iBoot ─► m1n1 ─► U-Boot ─► loader.efi ─► kernel (zroot's boot environment)
         │       │         │
         │       │         └ reads loader.conf, kernel and modules from ZFS
         │       └ finds the FreeBSD partition, starts loader.efi from a RAM disk
         └ builds the device tree, primes the SSD controller, starts the keyboard, shows the boot menu
```

All four stages up to the loader are one file, the *boot object*, which
macOS's `kmutil` installs as the stub's raw boot image. `boot/mkimage.sh`
builds it. A kernel update never touches it.

## iBoot

Apple silicon boots only macOS installs that iBoot knows. The stub is one;
with **Reduced Security** set for it in Startup Security Utility,
`kmutil configure-boot --raw` replaces its kernel with a raw image, which
iBoot loads and enters at offset 0x800 at EL2. iBoot also loads and starts
the coprocessors whose firmware is part of the boot (display, GPU, SSD,
always-on processor, SMC), which is why that firmware never appears on the
FreeBSD side.

## m1n1 (`boot/m1n1`)

Asahi Linux's m1n1, with the M5 (T8142) support it lacked. The changes, in
short:

- **Device tree hand-off** for T8142: the GPU firmware and its UAT page
  tables, the live display firmware mappings, the camera (ISP) firmware
  segments, and macOS 27.2's iBoot (mBoot-20457.41.3).
- **Memory that must stay unmapped**: the CTRR C and D ranges (read-only
  kernel text regions the secondaries still enforce) and the SEP firmware,
  as `no-map` reserved memory. Without them FreeBSD's secondary CPUs touch
  protected memory and the SMP boot hangs.
- **The SSD controller prime** (`M5_NVME_BOOT_PRIME`): m1n1 starts the ANS
  coprocessor and shuts it down cleanly before handing over. On a cold boot
  ANS otherwise does not come up for U-Boot.
- **The packed payload** (`M5_PACKED_BOOT_PAYLOAD`, `pack-native-loader.py`):
  the DT, RAM disk and U-Boot normally follow m1n1 in the file. The packed
  build stores them inside m1n1's own zero-filled BSS instead, and copies
  them out before clearing it, so the boot object is exactly as long as a
  plain m1n1. A longer combined image failed to start from a cold boot on
  the reference Mac, while the same-length one works; the cause was not
  pinned down.
- **The boot menu** (`M5_BOOT_MENU`, `src/bootmenu.c`): once the payload is
  prepared, m1n1 shows a menu: boot FreeBSD, or start the USB proxy (for a
  host to chainload a test image or run the hypervisor). Without a key
  press FreeBSD boots after five seconds. It replaces the old five-second
  proxy window at power-on.
- **The internal keyboard** (`src/mtpkbd.c`), for the menu. Its MTP
  firmware cannot be restarted once quiesced, so m1n1 starts it the way
  U-Boot used to (DART in bypass, RTKit buffers in the MTP's SRAM), and
  hands it on running: the device tree gets the session
  (`apple,rtkit-handoff = "mtp-live-v1"`, the buffer list, the DART stream
  in bypass) and the HID startup packets are replayed into the FIFO.
  U-Boot adopts that session without booting the firmware again, and
  FreeBSD's `apple_mtp` adopts it after U-Boot.
- **The framebuffer console** stays on in release builds, so a failure is
  visible.
- **Hypervisor fixes** for M5 (SMP guests, the watchdog, the PMGR hook), the
  internal PCIe bring-up for the N1 Wi-Fi chip, and the proxy's large
  payload transfers.

## The device tree (`boot/dts`)

`t8142-j815.dts` is Aurora Silicon's J815 device tree for Linux after the C
preprocessor. `build-dtb.sh` compiles it, plus a variant without
`/chosen/stdout-path`: that names the dockchannel UART, which U-Boot has no
driver for, and U-Boot hangs in its serial setup. The boot object uses the
variant. The two overlays add the codec and speaker-amplifier nodes the
audio drivers need; the loader applies them (`fdt_overlays`).

m1n1 fills in the per-machine values (MAC addresses, serial numbers,
calibration) at every boot.

## U-Boot (`boot/u-boot`)

Asahi's U-Boot, with the M5's memory map, its NVMe controller (the M5 has a
separate `nvmmu` register range for the queues), and the internal
keyboard (MTP), so the boot menu and loader prompt can be typed at. Its
configuration is `boot/u-boot-m5.config`, and it feeds the watchdog until
FreeBSD's `apple_wdog` takes it over.

Its boot command (`boot/boot-root.cmd`, stored in the DT's `/config`):

1. `nvme scan` and check that the install's partition has a GPT entry;
2. set `bootargs` to `rootdev=zfs:<pool>:` (the pool, not a dataset), or
   for a UFS install `rootdev=gptid:<partition UUID>` (from `part uuid`;
   the loader's disk numbers depend on U-Boot's device order, so the
   loader finds the partition by its UUID);
3. map the RAM disk m1n1 passed (`/chosen/linux,initrd-*`) as a block device
   with `blkmap`, load `EFI/BOOT/BOOTAA64.EFI` from it and `bootefi` it;
4. if the SSD is not there, print a message and let the watchdog reset the
   Mac after eight seconds.

The partition and the pool come from the boot menu: m1n1 reads the SSD's
GPT while it primes the NVMe controller (`src/bootdisk.c`), offers each
`freebsd-zfs` partition with the pool name from its ZFS label and each
`freebsd-ufs` partition that holds a UFS2 file system, and writes the boot
command for the one picked from the template
(`/config/eclipse,bootcmd-template`, `@PART@` and `@ROOTDEV@` open). If m1n1
cannot read the SSD, the built-in `/config/bootcmd` passes
`rootdev=search:`: the loader boots the first partition, in GPT order, with
a pool or a loader. Pool names must be unique across the installs: the
loader and the kernel find pools by name.

The installs are listed in partition order, except that those with GPT's
`bootme` attribute come first; the first one is the default. To make the
install on partition 4 the first and default:

```sh
gpart set -a bootme -i 4 nda0
gpart unset -a bootme -i 3 nda0   # if another install has it
```

## The FreeBSD loader

The RAM disk is a 16 MB FAT16 image holding only `loader.efi`. The loader
takes `rootdev` from its EFI load options (U-Boot's `bootargs`) and reads
everything else from the pool: `/boot/loader.conf`, the kernel, the
modules, the DT overlays and `/boot/firmware`. The loader settings the M5
needs are in `system/loader.conf`.

`loader.efi` is built from this tree (`freebsd/src/stand`), not taken from
the base system: the stock loader, given a `rootdev`, uses it as is and
skips what it does for a pool it finds by itself. This one treats a ZFS
`rootdev` like a found pool. `zfs:zroot:` boots the pool's `bootfs`, so
`bectl activate`, and `bectl activate -t` for one boot, choose the boot
environment, and the menu lists the boot environments (option 8). For the
same reason `loader.conf` sets no `vfs.root.mountfrom`: the loader mounts
the boot environment it booted, and a fixed value would mount
`zroot/ROOT/default` under another boot environment's kernel.

It also takes two `rootdev` forms of its own (`part_rootdev()` in
`efi/loader/main.c`): `gptid:<uuid>`, the GPT partition with that partition
UUID on any disk (a UFS root; its `/etc/fstab` then names the root for the
kernel), and `search:`, the first partition that holds a pool or a loader.

## The kernel

`GENERIC-MACH` is FreeBSD's arm64 `GENERIC` with 4 KiB pages and the hooks
the Darwin layer uses (the Mach syscall slots, `EVFILT_MACHPORT`,
`SV_ABI_DARWIN`, the `svc #0x80` trap). macOS uses 16 KiB pages, and the
bring-up started with a 16 KiB kernel, but ZFS on 16 KiB pages lost
pools after an export; on 4 KiB pages they re-import with matching file
hashes. The IOMMUs (DARTs) that cannot bypass translation get 16 KiB-granule
domains on the 4 KiB kernel.

## Development boots

- `boot/native.sh` chainloads an image over the proxy: m1n1, the DT, a FAT
  image with the loader and a kernel, and U-Boot, then waits for SSH. A
  kernel can be tried without installing anything.
- `tools/hv/run.sh` boots a kernel and RAM root under m1n1's hypervisor,
  with its console captured on the host. This is how the system was brought
  up, and how the installer runs.
- `boot/boot.cmd` is the boot command for both: it starts the loader from the
  RAM disk without the NVMe check.
