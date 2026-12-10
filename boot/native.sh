#!/bin/sh
# Boot FreeBSD natively (no hypervisor) from zroot on nda0p3, through the
# m1n1 proxy: chainload m1n1 + the noserial DT + a FAT boot image + U-Boot.
# The FAT image carries the loader, the kernel and zfs.ko; root is
# zfs:zroot/ROOT/default, so the system on the SSD runs. There is no
# console channel: the result is checked over SSH (Wi-Fi n1w0).
# Usage: [MAC_IP=addr] [SSH_WAIT=secs] native.sh [kernel]
# Set NATIVE_IMAGE=path to save the complete image without contacting the Mac.
# M1N1_BIN selects the m1n1 binary to prepend (for example, a timed proxy build).
# This is the development path (an image chainloaded over USB, the FAT tree
# from tools/hv); the image installed on the stub comes from mkimage.sh.
set -u
ROOT=$(cd "$(dirname "$0")/.." && pwd)
. "$ROOT/tools/env.sh"
FB=$HV
KERNEL=${1:-$KERNEL_FILE}
KOBJ=$(dirname "$KERNEL")
export PYTHONPATH=$PROXY
export USE_CLANG=1 ARCH=aarch64-none-elf PATH=$TOOLCHAIN_BIN:$PATH
LOG=$LOGS/native-$(date +%Y%m%d-%H%M%S)-$$.txt
STAGE=$(mktemp -d "${TMPDIR:-/tmp}/m1n1-native.XXXXXX") || exit 1
trap 'rm -rf -- "$STAGE"' EXIT
trap 'exit 1' HUP INT TERM

# The FAT boot image: the HV image's loader tree, without the RAM root.
cp -Rp "$FB/fat" "$STAGE/fat" || exit 1
rm -f "$STAGE/fat/boot/mfsroot.gz"
# NATIVE_MFSROOT=file.gz: boot that RAM root instead of zroot.
[ -n "${NATIVE_MFSROOT:-}" ] && { cp "$NATIVE_MFSROOT" "$STAGE/fat/boot/mfsroot.gz" || exit 1; }
chmod u+w "$STAGE/fat/boot/kernel/kernel" 2>/dev/null
cp "$KERNEL" "$STAGE/fat/boot/kernel/kernel" || exit 1
cp "$(find "$KOBJ/modules" -name zfs.ko | head -1)" "$STAGE/fat/boot/kernel/zfs.ko" || exit 1
{
	# Natively: no apple_wdog keepalive (its dev-loop kicks stop after
	# 600 s); without it apple_wdog disables the watchdog U-Boot armed
	# (60 s) as it attaches. No verbose boot: the framebuffer console is
	# slow enough to let U-Boot's watchdog fire before apple_wdog attaches.
	grep -Ev '^(mfsroot_|vfs.root.mountfrom|init_path|init_shell|console|boot_serial|boot_multicons|m1n1\.|hw.apple_wdog|boot_verbose|verbose_loading)' \
	    "$FB/fat/boot/loader.conf"
	if [ -n "${NATIVE_MFSROOT:-}" ]; then
		printf 'console="efi"\nmfsroot_load="YES"\nmfsroot_type="md_image"\nmfsroot_name="/boot/mfsroot"\n'
		printf 'vfs.root.mountfrom="ufs:/dev/md0"\ninit_path="/rescue/init"\ninit_shell="/rescue/sh"\n'
	else
		printf 'console="efi"\nzfs_load="YES"\nvfs.root.mountfrom="zfs:zroot/ROOT/default"\n'
	fi
	# No console log reaches the host natively: a panic waits on screen
	# for a key instead of rebooting.
	printf 'kern.panic_reboot_wait_time="-1"\n'
	# U-Boot's EFI text console rejects the menu's escape sequences, one
	# slow complaint each: no menu, colors or countdown on proxy boots.
	printf 'beastie_disable="YES"\nloader_color="NO"\nautoboot_delay="0"\n'
	# NATIVE_LOADER: extra loader.conf lines for a test boot.
	[ -n "${NATIVE_LOADER:-}" ] && printf '%s\n' "$NATIVE_LOADER"
} > "$STAGE/fat/boot/loader.conf"
makefs -t msdos -o fat_type=16,volume_label=FBSDBOOT -s "${BOOT_DISK_SIZE:-64m}" \
    "$STAGE/disk.img" "$STAGE/fat" > /dev/null || exit 1
$PY -I -c '
import struct, gzip, sys
d = open(sys.argv[1], "rb").read()
open(sys.argv[2], "wb").write(gzip.compress(b"m1n1_initramfs" + struct.pack("<I", len(d)) + d, 1))' \
    "$STAGE/disk.img" "$STAGE/disk.initramfs.gz" || exit 1

# U-Boot (the normal build: it feeds the watchdog until FreeBSD's apple_wdog
# takes over) runs boot.cmd from the DT.
DTB=$STAGE/native.dtb
cp "${NATIVE_DTB:-$OBJ/dtb/t8142-j815-noserial.dtb}" "$DTB" || exit 1
/usr/local/bin/fdtput -c "$DTB" /config 2>/dev/null
/usr/local/bin/fdtput -t s "$DTB" /config bootdelay 0 || exit 1
/usr/local/bin/fdtput -t s "$DTB" /config bootcmd "$(cat "$ROOT/boot/boot.cmd")" || exit 1
cat "${M1N1_BIN:-$M1N1/build/m1n1.bin}" "$DTB" "$STAGE/disk.initramfs.gz" \
    "$OBJ/u-boot-normal/u-boot-nodtb.bin" > "$STAGE/payload.bin" || exit 1
if [ -n "${NATIVE_IMAGE:-}" ]; then
	cp "$STAGE/payload.bin" "$NATIVE_IMAGE" || exit 1
	printf 'Native boot image saved to %s\n' "$NATIVE_IMAGE"
	exit 0
fi
grep -E 'console|zfs|mountfrom' "$STAGE/fat/boot/loader.conf" | tee -a "$LOG"
: "${MAC_IP:?set MAC_IP (the Mac's Wi-Fi address) in local.env}"

while [ ! -e /dev/cuaU0 ]; do sleep 1; done
sleep 2
# A hang before apple_wdog's keepalive reboots the Mac back into m1n1.
timeout 60 $PY $ROOT/tools/hv/wdt_arm.py 170 >> "$LOG" 2>&1
cd "$PROXY" || exit 1
echo "== native chainload $(date)" | tee -a "$LOG"
timeout 120 $PY tools/chainload.py -r "$STAGE/payload.bin" >> "$LOG" 2>&1
echo "== chainload exit $?" | tee -a "$LOG"

# Wait for SSH on the Wi-Fi address.
i=0
while [ "$i" -lt "${SSH_WAIT:-240}" ]; do
	if ssh -o BatchMode=yes -o ConnectTimeout=5 -o StrictHostKeyChecking=accept-new \
	    "$MAC_USER@$MAC_IP" 'uname -a; uptime' >> "$LOG" 2>&1; then
		echo "== SSH up after ${i} s: $MAC_USER@$MAC_IP" | tee -a "$LOG"
		exit 0
	fi
	sleep 5
	i=$((i + 10))
done
echo "== no SSH after ${SSH_WAIT:-240} s; proxy device: $(ls /dev/cuaU0 2>/dev/null || echo absent)" | tee -a "$LOG"
exit 1
