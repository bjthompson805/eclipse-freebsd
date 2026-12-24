#!/bin/sh
# Build eclipse-installer.img, the installer new users copy to the transfer
# partition next to eclipse-boot.bin and start from m1n1's boot menu.
#
# The image is a small MBR disk:
#   slice 1  FAT, the boot slice: the loader (EFI/BOOT/BOOTAA64.EFI, this
#            tree's, as in the boot object), the kernel and its modules, and
#            the installer's RAM root (boot/mfsroot.gz). U-Boot reads only
#            this slice into memory (boot/install.cmd reads the first
#            512 MiB of the file) and starts the loader from it.
#   slice 2  UFS, the distribution sets (freebsd-dist/): FreeBSD's own
#            base.txz for the release, checked against its MANIFEST; this
#            repository's kernel.txz (the kernel, its modules, the DRM
#            modules, the DT overlays) and eclipse.txz (the M5 loader
#            settings; the n1w0, darwin and eclipse_firmware services;
#            eclipsefw and eclipse-firmware; the pkg repository of this
#            system's patched packages, system/pkg). The installer attaches the
#            file again from the transfer partition to read them.
#
# The RAM root is the release's base minus its toolchain, headers, static
# libraries and manuals, with bsdinstall's scripts from this tree (the
# partition-only install: scripts/auto, targetpart, eclipseconfig),
# apfsinfo, eclipsefw and eclipse-firmware (the firmware from the transfer
# partition). Its /etc/rc is tools/installer/rc.
#
# Usage: mkinstaller.sh [output]   (default $OBJ/installer/eclipse-installer.img)
# Needs: the kernel and modules (tools/build/kbuild.sh with MODULES=1), the
# DRM modules (tools/build/drmkbuild.sh), the DT overlays
# (boot/build-dtb.sh) and this tree's loader.efi (boot/mkimage.sh builds
# it, or set LOADER_EFI). Runs on FreeBSD/arm64 (it compiles apfsinfo for
# the RAM root).
set -eu
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
. "$ROOT/tools/env.sh"
I=$OBJ/installer
OUT=${1:-$I/eclipse-installer.img}
REL=${FREEBSD_RELEASE:-15.1-RELEASE}
RDL=$DL/freebsd-$REL
URL=${FREEBSD_MIRROR:-https://download.freebsd.org/releases}/arm64/aarch64/$REL
BSDI=$SRC/usr.sbin/bsdinstall/scripts
BOOT_SLICE=384m	# boot/install.cmd reads 512 MiB: slice 1 must end before that
step() { echo "== $*"; }

[ "$(uname -p)" = aarch64 ] || { echo "run this on FreeBSD/arm64 (it compiles apfsinfo)" >&2; exit 1; }
LOADER_EFI=${LOADER_EFI:-$OBJ/boot/fat/EFI/BOOT/BOOTAA64.EFI}
[ -f "$LOADER_EFI" ] || { echo "no loader.efi at $LOADER_EFI: run boot/mkimage.sh (or set LOADER_EFI)" >&2; exit 1; }
[ -f "$KOBJ/kernel" ] || { echo "no kernel at $KOBJ: run tools/build/kbuild.sh" >&2; exit 1; }
[ -n "$(find "$OBJ/drm-kmod" -name '*.ko' 2>/dev/null | head -1)" ] ||
    { echo "no DRM modules in $OBJ/drm-kmod: run tools/build/drmkbuild.sh" >&2; exit 1; }

rm -rf "$I/stage"
mkdir -p "$I/stage" "$RDL"
S=$I/stage

step "FreeBSD $REL base set"
for f in MANIFEST base.txz; do
	[ -f "$RDL/$f" ] || fetch -q -o "$RDL/$f" "$URL/$f"
done
want=$(awk '$1 == "base.txz" { print $2 }' "$RDL/MANIFEST")
[ "$(sha256 -q "$RDL/base.txz")" = "$want" ] || { echo "base.txz: checksum mismatch" >&2; exit 1; }

step "kernel.txz: the kernel, its modules, DRM, DT overlays"
k=$S/kernel
mkdir -p "$k/boot/kernel" "$k/boot/modules" "$k/boot/dtb/overlays"
cp "$KOBJ/kernel" "$k/boot/kernel/kernel"
find "$KOBJ/modules" -name '*.ko' -exec cp {} "$k/boot/kernel/" \;
kldxref "$k/boot/kernel"
find "$OBJ/drm-kmod" -name '*.ko' -exec cp {} "$k/boot/modules/" \;
kldxref "$k/boot/modules"
cp "$OBJ"/dtb/overlays/*.dtbo "$k/boot/dtb/overlays/"

step "eclipse.txz: the M5 settings, services and firmware tools"
e=$S/eclipse
mkdir -p "$e/boot/loader.conf.d" "$e/boot/firmware/apple" "$e/usr/local/etc/rc.d" \
    "$e/usr/local/sbin" "$e/usr/local/etc/pkg/repos" "$e/usr/local/etc/pkg/keys"
cp "$ROOT/system/loader.conf" "$e/boot/loader.conf.d/eclipse.conf"
cp "$ROOT/system/pkg/eclipse.conf" "$e/usr/local/etc/pkg/repos/"
cp "$ROOT/system/pkg/eclipse.pub" "$e/usr/local/etc/pkg/keys/"
install -m 555 "$ROOT"/system/rc.d/* "$e/usr/local/etc/rc.d/"
cc -O2 -Wall -o "$e/usr/local/sbin/eclipsefw" "$ROOT/tools/installer/eclipsefw.c" \
    -lfetch -lz -lcrypto
install -m 555 "$ROOT/system/eclipse-firmware" "$e/usr/local/sbin/"

step "the distribution slice"
d=$S/dist/freebsd-dist
mkdir -p "$d"
cp "$RDL/base.txz" "$d/"
tar -cJf "$d/kernel.txz" --uid 0 --gid 0 -C "$k" boot
tar -cJf "$d/eclipse.txz" --uid 0 --gid 0 -C "$e" boot usr
{
	grep '^base.txz	' "$RDL/MANIFEST"
	for s in kernel eclipse; do
		case $s in
		kernel) desc='"Kernel (MANDATORY)"' ;;
		eclipse) desc='"Eclipse FreeBSD M5 settings (MANDATORY)"' ;;
		esac
		printf '%s.txz\t%s\t%s\t%s\t%s\ton\n' "$s" "$(sha256 -q "$d/$s.txz")" \
		    "$(tar -tf "$d/$s.txz" | wc -l | tr -d ' ')" "$s" "$desc"
	done
} > "$d/MANIFEST"
makefs -t ffs -o version=2,label=ECLIPSEDIST -b 5% "$S/dist.ufs" "$S/dist" > /dev/null

step "the installer's RAM root"
m=$S/mfs
mkdir -p "$m"
tar -xf "$RDL/base.txz" -C "$m" \
    --exclude './boot' --exclude './usr/include' --exclude './usr/lib/clang' \
    --exclude './usr/lib/debug' --exclude './usr/share/man' --exclude './usr/share/doc' \
    --exclude './usr/share/examples' --exclude './usr/share/i18n' --exclude './usr/share/dict' \
    --exclude './usr/share/games' --exclude './usr/lib/*.a' \
    --exclude './usr/lib/libprivatellvm*' --exclude './usr/lib/libprivateclang*' \
    --exclude './usr/lib/libprivatelldb*' --exclude './usr/bin/clang*' \
    --exclude './usr/bin/lldb*' --exclude './usr/bin/llvm-*' --exclude './usr/bin/ld.lld' \
    --exclude './usr/bin/nm' --exclude './usr/bin/objcopy' --exclude './usr/bin/objdump' \
    --exclude './usr/bin/readelf' --exclude './usr/bin/size' --exclude './usr/bin/strip'
for f in auto targetpart eclipseconfig; do
	install -m 555 "$BSDI/$f" "$m/usr/libexec/bsdinstall/$f"
done
cc -O2 -Wall -o "$m/usr/libexec/bsdinstall/apfsinfo" "$ROOT/tools/installer/apfsinfo.c"
mkdir -p "$m/usr/local/sbin"
install -m 555 "$e/usr/local/sbin/eclipsefw" "$e/usr/local/sbin/eclipse-firmware" \
    "$m/usr/local/sbin/"
install -m 555 "$ROOT/tools/installer/rc" "$m/etc/rc"
: > "$m/etc/fstab"
mtree -c -k type,mode,link,uid,gid -p "$m" |
    sed -E 's/uid=[0-9]+/uid=0/; s/gid=[0-9]+/gid=0/' > "$S/mfs.spec"
makefs -t ffs -o version=2 -b 30% -F "$S/mfs.spec" "$S/mfsroot" "$m" > /dev/null

step "the boot slice"
b=$S/boot
mkdir -p "$b/EFI/BOOT"
cp "$LOADER_EFI" "$b/EFI/BOOT/BOOTAA64.EFI"
tar -xf "$RDL/base.txz" -C "$b" ./boot/lua ./boot/defaults ./boot/fonts
cp -R "$k/boot/kernel" "$b/boot/"
cp "$ROOT/tools/installer/loader.conf" "$b/boot/loader.conf"
gzip -9 -c "$S/mfsroot" > "$b/boot/mfsroot.gz"
used=$(du -sm "$b" | awk '{ print $1 }')
[ "$used" -lt 360 ] || { echo "the boot slice holds ${used} MB; it must fit $BOOT_SLICE" >&2; exit 1; }
makefs -t msdos -o fat_type=32,sectors_per_cluster=8,volume_label=ECLIPSEINST \
    -s "$BOOT_SLICE" "$S/boot.fat" "$b" > /dev/null

step "the image"
mkimg -s mbr -f raw -p fat32lba:="$S/boot.fat" -p freebsd:="$S/dist.ufs" -o "$OUT"
ls -l "$OUT"
sha256 "$OUT"
