#!/bin/sh
# Build eclipse-installer.img, the live image new users copy to the transfer
# partition next to eclipse-boot.bin and start from m1n1's boot menu. It
# works like a bootable USB stick: its root is read-only and compressed,
# what the live system changes lives in memory, and nothing writes the image
# but live.sh, once, to add the Mac's firmware to the boot slice
# (/boot/firmware/apple, preloaded by the loader).
#
# The image is an MBR disk:
#   slice 1  FAT, the boot slice: the loader (EFI/BOOT/BOOTAA64.EFI, this
#            tree's, as in the boot object), the kernel and its modules, and
#            a small RAM root (boot/mfsroot.gz: FreeBSD's /rescue and
#            live.sh). U-Boot reads only this slice into memory
#            (boot/install.cmd reads the first 512 MiB of the file) and
#            starts the loader from it. The live system's /boot is this
#            slice's.
#   slice 2  the live root: UFS compressed with mkuzip (zstd), read through
#            geom_uzip. live.sh attaches the file again from the transfer
#            partition, mounts this on /live, and init chroots into it.
#
# The live root is the release's base minus its toolchain, headers, static
# libraries and manuals, with bsdinstall's scripts from this tree (the
# partition-only install: scripts/auto, targetpart, eclipseconfig, and
# eclipseinstall, the graphical installer's, with the time, services and
# hardening steps it runs without their dialogs),
# apfsinfo, eclipsefw and eclipse-firmware (the firmware from the transfer
# partition), and the distribution sets bsdinstall installs
# (/usr/freebsd-dist): FreeBSD's own base.txz for the release, checked
# against its MANIFEST; this repository's kernel.txz (the kernel, its
# modules, the DRM modules, the DT overlays) and eclipse.txz (the M5 loader
# settings; the n1w0, darwin and eclipse_firmware services; eclipsefw and
# eclipse-firmware; the pkg repository of this system's patched packages,
# system/pkg). The desktop (desktop.sh): Hyprland, eclipse-shell and the
# apps of an Eclipse FreeBSD desktop, and the recovery user, who logs in by
# itself into it (live/eclipse-live-session); the text installer
# (eclipse-text-installer) when graphics do not work.
#
# Usage: sudo sh mkinstaller.sh [output]
#   (default $OBJ/installer/eclipse-installer.img, owned by the sudo user)
# Needs: the kernel and modules (tools/build/kbuild.sh with MODULES=1), the
# DRM modules (tools/build/drmkbuild.sh), the DT overlays
# (boot/build-dtb.sh), this tree's loader.efi (boot/mkimage.sh builds it,
# or set LOADER_EFI), an eclipse-shell checkout (desktop.sh), and the
# network (FreeBSD's packages, Eclipse's repository, eclipse-shell's
# crates). Runs on FreeBSD/arm64 (it compiles for the image).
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
[ "$(id -u)" = 0 ] || { echo "run this as root (sudo sh $0): it installs packages into the live root" >&2; exit 1; }
LOADER_EFI=${LOADER_EFI:-$OBJ/boot/fat/EFI/BOOT/BOOTAA64.EFI}
[ -f "$LOADER_EFI" ] || { echo "no loader.efi at $LOADER_EFI: run boot/mkimage.sh (or set LOADER_EFI)" >&2; exit 1; }
[ -f "$KOBJ/kernel" ] || { echo "no kernel at $KOBJ: run tools/build/kbuild.sh" >&2; exit 1; }
[ -n "$(find "$OBJ/drm-kmod" -name '*.ko' 2>/dev/null | head -1)" ] ||
    { echo "no DRM modules in $OBJ/drm-kmod: run tools/build/drmkbuild.sh" >&2; exit 1; }

# base's tar sets the system immutable flag on some files (libc, passwd).
[ ! -d "$I/stage" ] || chflags -R 0 "$I/stage"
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

step "the distribution sets"
m=$S/live
d=$m/usr/freebsd-dist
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

step "the live root"
# The whole base first: the desktop's build (eclipse-shell) needs its
# compiler. What the image does not need goes after it.
tar -xpf "$RDL/base.txz" -C "$m"
# eclipse.txz's services, firmware tools and pkg repository, as an install
# has them (not its loader settings: /boot is the boot slice's).
tar -xpJf "$d/eclipse.txz" -C "$m" usr
for f in auto targetpart eclipseconfig eclipseinstall time services hardening; do
	install -m 555 "$BSDI/$f" "$m/usr/libexec/bsdinstall/$f"
done
cc -O2 -Wall -o "$m/usr/libexec/bsdinstall/apfsinfo" "$ROOT/tools/installer/apfsinfo.c"
install -m 555 "$ROOT/tools/installer/eclipse-text-installer" "$m/usr/local/sbin/"
: > "$m/etc/fstab"

sh "$ROOT/tools/installer/desktop.sh" "$m"

step "what the live root does not need from base"
# The toolchain and its libraries, the debug files, tests, manuals and docs.
rm -rf "$m/boot" "$m/usr/include" "$m/usr/lib/clang" "$m/usr/lib/debug" "$m/usr/tests" \
    "$m/usr/share/man" "$m/usr/share/doc" "$m/usr/share/examples" "$m/usr/share/dict" \
    "$m"/usr/lib/libprivatellvm* "$m"/usr/lib/libprivateclang* \
    "$m"/usr/lib/libprivatelldb* "$m"/usr/bin/clang* "$m"/usr/bin/lldb* "$m"/usr/bin/llvm-*
for f in addr2line ar c++ c++filt cc cpp gcov ld ld.lld nm objcopy objdump ranlib readelf \
    size strings strip; do
	rm -f "$m/usr/bin/$f"
done
find "$m/usr/lib" -maxdepth 1 -name '*.a' -delete
sh "$ROOT/tools/installer/check-elf.sh" "$m"

# Mount points for live.sh: /boot (the boot slice's), /rw (memory), the
# transfer partition.
mkdir -p "$m/boot" "$m/rw" "$m/media/transfer"
mtree -c -k type,mode,link,uid,gid -p "$m" > "$S/live.spec"
makefs -t ffs -o version=2,label=ECLIPSELIVE -b 5% -F "$S/live.spec" "$S/live.ufs" "$m" > /dev/null
mkuzip -A zstd -C 19 -d -j "$(sysctl -n hw.ncpu)" -s 131072 -o "$S/live.uzip" "$S/live.ufs" > /dev/null
echo "live root: $(( $(stat -f %z "$S/live.ufs") >> 20 )) MB, compressed $(( $(stat -f %z "$S/live.uzip") >> 20 )) MB"

step "the RAM root"
r=$S/ram
mkdir -p "$r/bin" "$r/dev" "$r/transfer" "$r/live" "$r/bootfs" \
    "$r/boot/firmware/apple"	# where the drivers look at the first start (live.sh)
tar -xf "$RDL/base.txz" -C "$r" ./rescue ./etc/login.conf ./etc/login.conf.db	# init's login class
ln -s ../rescue/sh "$r/bin/sh"	# init's single-user shell
mkdir -p "$r/etc"
: > "$r/etc/fstab"	# mount(8) reads it (live.sh's remounts of the transfer partition)
install -m 555 "$ROOT/tools/installer/live.sh" "$r/live.sh"
mtree -c -k type,mode,link,uid,gid -p "$r" |
    sed -E 's/uid=[0-9]+/uid=0/; s/gid=[0-9]+/gid=0/' > "$S/ram.spec"
makefs -t ffs -o version=2 -b 10% -F "$S/ram.spec" "$S/mfsroot" "$r" > /dev/null

step "the boot slice"
b=$S/boot
mkdir -p "$b/EFI/BOOT"
cp "$LOADER_EFI" "$b/EFI/BOOT/BOOTAA64.EFI"
tar -xf "$RDL/base.txz" -C "$b" ./boot/lua ./boot/defaults ./boot/fonts
cp -R "$k/boot/kernel" "$k/boot/modules" "$k/boot/dtb" "$b/boot/"
cp "$ROOT/tools/installer/loader.conf" "$b/boot/loader.conf"
# The Mac's own settings (GPU, audio overlays, battery, backlight) as an
# install has them; loader.conf has only what the live system adds.
mkdir -p "$b/boot/loader.conf.d"
cp "$ROOT/system/loader.conf" "$b/boot/loader.conf.d/eclipse.conf"
gzip -9 -c "$S/mfsroot" > "$b/boot/mfsroot.gz"
used=$(du -sm "$b" | awk '{ print $1 }')
# Room is left for the Mac's firmware (~40 MB), which live.sh adds.
[ "$used" -lt 300 ] || { echo "the boot slice holds ${used} MB; it must fit $BOOT_SLICE with the firmware" >&2; exit 1; }
makefs -t msdos -o fat_type=32,sectors_per_cluster=8,volume_label=ECLIPSEINST \
    -s "$BOOT_SLICE" "$S/boot.fat" "$b" > /dev/null

step "the image"
mkimg -s mbr -f raw -p fat32lba:="$S/boot.fat" -p freebsd:="$S/live.uzip" -o "$OUT"
[ -z "${SUDO_USER:-}" ] || chown "$SUDO_USER" "$OUT"
ls -l "$OUT"
sha256 "$OUT"
