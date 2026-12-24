#!/bin/sh
# Build the boot object that macOS's kmutil installs on the stub volume
# (docs/install.md). It is one raw m1n1 image that carries everything up to
# FreeBSD's loader:
#
#   m1n1    packed build: the payload below rides in m1n1's own BSS, so the
#           file is exactly as long as a plain m1n1 (a longer combined image
#           failed to cold-boot; see docs/boot.md); the boot menu, which
#           starts the internal keyboard (the MTP) and hands it on running
#           (src/bootmenu.c, src/mtpkbd.c); ANS (the NVMe controller)
#           primed and shut down cleanly for U-Boot
#   DT      t8142-j815-noserial.dtb with U-Boot's boot command in /config,
#           the MTP keyboard handed over running and a 150 s watchdog
#   FAT16   a RAM disk holding only loader.efi, as EFI/BOOT/BOOTAA64.EFI
#   U-Boot  the normal build, which feeds the watchdog until apple_wdog
#
# U-Boot checks that the chosen partition has a GPT entry, then starts
# loader.efi with rootdev=zfs:<pool>: (or, for UFS, gptid:<partition UUID>),
# so the loader, kernel and modules all come from the install (for ZFS the
# pool's boot environment, its bootfs as bectl activate sets it) and kernel
# updates need no new boot object. boot-root.cmd is the command with @PART@
# and @ROOTDEV@ left open: m1n1's menu fills them in for the install it
# finds and the user picks (/config/eclipse,bootcmd-template);
# /config/bootcmd has rootdev=search: (the loader's first partition with an
# install) for when m1n1 cannot read the SSD.
#
# Usage: mkimage.sh [output]   (default $OBJ/boot/eclipse-boot.bin)
# LOADER_EFI: the arm64 loader.efi (default: built here from $SRC/stand on
# an arm64 host, else world.sh's $OBJ/world/boot/loader.efi). It must be
# this tree's loader: a stock one takes rootdev=zfs:zroot: as the pool's top
# dataset, which holds no /boot.
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
. "$ROOT/tools/env.sh"
OUT=${1:-$OBJ/boot/eclipse-boot.bin}
B=$OBJ/boot
mkdir -p "$B"

if [ -z "${LOADER_EFI:-}" ] && [ "$(uname -p)" != aarch64 ]; then
	LOADER_EFI=$OBJ/world/boot/loader.efi
elif [ -z "${LOADER_EFI:-}" ]; then
	echo "building the loader from $SRC/stand (log: $B/stand.log)"
	(cd "$SRC/stand" && env MAKEOBJDIRPREFIX="$B/stand" \
	    make -j"$(sysctl -n hw.ncpu)" WITHOUT_DEBUG_FILES=1 obj all) > "$B/stand.log" 2>&1 ||
	    { tail -20 "$B/stand.log" >&2; exit 1; }
	LOADER_EFI=$(cd "$SRC/stand/efi/loader_lua" && env MAKEOBJDIRPREFIX="$B/stand" make -V .OBJDIR)/loader_lua.efi
fi
[ -f "$LOADER_EFI" ] || { echo "no arm64 loader.efi at $LOADER_EFI (set LOADER_EFI)" >&2; exit 1; }

# U-Boot and the device trees. U-Boot is always (re)built, so a stale build
# never goes into the image; boot-root.cmd needs its blkmap command.
sh "$ROOT/boot/build-uboot.sh" normal > "$B/u-boot.log" 2>&1 ||
    { tail -20 "$B/u-boot.log" >&2; exit 1; }
grep -qx 'CONFIG_CMD_BLKMAP=y' "$OBJ/u-boot-normal/.config" ||
    { echo "U-Boot lacks the blkmap command that boot-root.cmd needs" >&2; exit 1; }
sh "$ROOT/boot/build-dtb.sh" > /dev/null

# m1n1, packed build. A clean rebuild, since the defines change objects
# that a normal build shares.
(cd "$M1N1" && gmake clean > /dev/null)
sh "$ROOT/boot/build-m1n1.sh" \
    "EXTRA_CFLAGS=-isystem $TOOLCHAIN_INCLUDE -DM5_BOOT_MENU=1 -DM5_NVME_BOOT_PRIME=1 -DM5_PACKED_BOOT_PAYLOAD=1"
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

# The DT, with U-Boot's boot command and no boot delay. The MTP (the internal
# keyboard) is left running for FreeBSD: its firmware cannot be restarted
# once quiesced, and U-Boot's MTP keyboard is what types at the loader menu.
# The watchdog timeout is 150 s, as in the first boot object that booted.
cp "$OBJ/dtb/t8142-j815-noserial.dtb" "$B/boot.dtb"
fdtput=/usr/local/bin/fdtput
$fdtput -c "$B/boot.dtb" /config 2>/dev/null || :
$fdtput -t s "$B/boot.dtb" /config bootdelay 0
# U-Boot's (old) hush starts a single-quoted string at any ', even inside
# double quotes: one in a message made install.cmd a syntax error, and
# U-Boot crashed and reset the Mac.
for c in boot-root.cmd install.cmd; do
	! grep -q "'" "$ROOT/boot/$c" ||
	    { echo "boot/$c has a ' (U-Boot's hush reads it as a quote)" >&2; exit 1; }
done
bootcmd=$(cat "$ROOT/boot/boot-root.cmd")
$fdtput -t s "$B/boot.dtb" /config eclipse,bootcmd-template "$bootcmd"
# Without m1n1's choice: partition 1 (any GPT entry passes U-Boot's check)
# and rootdev=search:, the loader's first partition with a pool or a loader.
bootcmd=$(printf '%s' "$bootcmd" | sed 's/@PART@/1/; s/@ROOTDEV@/search:/')
$fdtput -t s "$B/boot.dtb" /config bootcmd "$bootcmd"
# The installer (install.cmd): @FATPARTS@ is the FAT partitions m1n1 found.
$fdtput -t s "$B/boot.dtb" /config eclipse,installcmd-template "$(cat "$ROOT/boot/install.cmd")"
$fdtput -t s "$B/boot.dtb" /soc/mtp@394600000 status okay
$fdtput "$B/boot.dtb" /soc/mtp@394600000 apple,rtkit-keep-running
$fdtput -t u "$B/boot.dtb" /soc/watchdog@3882b0000 timeout-sec 150

# Append, then move the payload into m1n1's BSS.
cat "$B/m1n1-packed.bin" "$B/boot.dtb" "$B/fat.initramfs.gz" \
    "$OBJ/u-boot-normal/u-boot-nodtb.bin" > "$B/appended.bin"
python3 -I "$ROOT/boot/pack-native-loader.py" "$B/m1n1-packed-raw.elf" \
    "$B/m1n1-packed.bin" "$B/appended.bin" "$OUT"
ls -l "$OUT"
sha256 "$OUT"
