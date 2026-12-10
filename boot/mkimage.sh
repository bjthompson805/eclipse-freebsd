#!/bin/sh
# Build the boot object that macOS's kmutil installs on the stub volume
# (docs/install.md). It is one raw m1n1 image that carries everything up to
# FreeBSD's loader:
#
#   m1n1    packed build: the payload below rides in m1n1's own BSS, so the
#           file is exactly as long as a plain m1n1 (a longer combined image
#           failed to cold-boot; see docs/boot.md); a 5-second USB proxy
#           window at power-on; ANS (the NVMe controller) primed and shut
#           down cleanly for U-Boot
#   DT      t8142-j815-noserial.dtb with U-Boot's boot command in /config
#   FAT16   a RAM disk holding only loader.efi, as EFI/BOOT/BOOTAA64.EFI
#   U-Boot  the normal build, which feeds the watchdog until apple_wdog
#
# U-Boot checks that nvme 0:3 has a GPT entry, then starts loader.efi with
# rootdev=zfs:zroot/ROOT/default:, so the loader, kernel and modules all come
# from the ZFS pool and kernel updates need no new boot object.
#
# Usage: mkimage.sh [output]   (default $OBJ/boot/eclipse-boot.bin)
# LOADER_EFI: the arm64 loader.efi (default /boot/loader.efi on an arm64
# host, else $DL/loader.efi, e.g. extracted from FreeBSD's arm64 base.txz).
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
. "$ROOT/tools/env.sh"
OUT=${1:-$OBJ/boot/eclipse-boot.bin}
B=$OBJ/boot
mkdir -p "$B"

if [ -z "${LOADER_EFI:-}" ]; then
	if [ "$(uname -p)" = aarch64 ]; then LOADER_EFI=/boot/loader.efi; else LOADER_EFI=$DL/loader.efi; fi
fi
[ -f "$LOADER_EFI" ] || { echo "no arm64 loader.efi at $LOADER_EFI (set LOADER_EFI)" >&2; exit 1; }

# U-Boot and the device trees.
[ -f "$OBJ/u-boot-normal/u-boot-nodtb.bin" ] || sh "$ROOT/boot/build-uboot.sh" normal
sh "$ROOT/boot/build-dtb.sh" > /dev/null

# m1n1, packed build. A clean rebuild, since the defines change objects
# that a normal build shares.
(cd "$M1N1" && gmake clean > /dev/null)
sh "$ROOT/boot/build-m1n1.sh" \
    "EXTRA_CFLAGS=-isystem $TOOLCHAIN_INCLUDE -DEARLY_PROXY_TIMEOUT=5 -DM5_NVME_BOOT_PRIME=1 -DM5_PACKED_BOOT_PAYLOAD=1"
cp "$M1N1/build/m1n1.bin" "$B/m1n1-packed.bin"
cp "$M1N1/build/m1n1-raw.elf" "$B/m1n1-packed-raw.elf"

# The loader-only FAT16 RAM disk, wrapped the way m1n1 hands an initramfs on.
rm -rf "$B/fat"
mkdir -p "$B/fat/EFI/BOOT"
cp "$LOADER_EFI" "$B/fat/EFI/BOOT/BOOTAA64.EFI"
# FAT16 needs at least 4085 clusters: 32 MB (mostly zeros, so it compresses away).
rm -f "$B/fat.img"
makefs -t msdos -o fat_type=16,volume_label=FBSDBOOT -s 32m "$B/fat.img" "$B/fat" > /dev/null
python3 -I -c '
import struct, gzip, sys
d = open(sys.argv[1], "rb").read()
open(sys.argv[2], "wb").write(gzip.compress(b"m1n1_initramfs" + struct.pack("<I", len(d)) + d, 1))' \
    "$B/fat.img" "$B/fat.initramfs.gz"

# The DT, with U-Boot's boot command and no boot delay.
cp "$OBJ/dtb/t8142-j815-noserial.dtb" "$B/boot.dtb"
/usr/local/bin/fdtput -c "$B/boot.dtb" /config 2>/dev/null || :
/usr/local/bin/fdtput -t s "$B/boot.dtb" /config bootdelay 0
/usr/local/bin/fdtput -t s "$B/boot.dtb" /config bootcmd "$(cat "$ROOT/boot/boot-zroot.cmd")"

# Append, then move the payload into m1n1's BSS.
cat "$B/m1n1-packed.bin" "$B/boot.dtb" "$B/fat.initramfs.gz" \
    "$OBJ/u-boot-normal/u-boot-nodtb.bin" > "$B/appended.bin"
python3 -I "$ROOT/boot/pack-native-loader.py" "$B/m1n1-packed-raw.elf" \
    "$B/m1n1-packed.bin" "$B/appended.bin" "$OUT"
ls -l "$OUT"
sha256 "$OUT"
