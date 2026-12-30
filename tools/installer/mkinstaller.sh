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
# settings; the n1w0, darwin, eclipse_bootok and eclipse_firmware services; the
# DNS resolver's settings; eclipsefw,
# eclipse-firmware, eclipse-update and the Darwin layer's setup commands; the
# pkg repository of this system's packages, system/pkg; speakersafetyd; this
# tree's powerd and hccontrol), both made from the
# packages of tools/pkg/base.sh. The desktop (desktop.sh): Hyprland,
# eclipse-shell and the
# apps of an Eclipse FreeBSD desktop, and the recovery user, who logs in by
# itself into it (live/eclipse-live-session); the text installer
# (eclipse-text-installer) when graphics do not work.
#
# Usage: sudo sh mkinstaller.sh [output]
#   (default $OBJ/installer/eclipse-installer.img, owned by the sudo user)
# Needs: the base packages (tools/pkg/base.sh, which says what it needs
# itself), this tree's loader.efi (boot/mkimage.sh builds it,
# or set LOADER_EFI), an eclipse-shell checkout (desktop.sh), and the
# network (FreeBSD's packages, Eclipse's repository, eclipse-shell's
# crates). Runs on FreeBSD/arm64 (it compiles for the image).
set -eu
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
. "$ROOT/tools/env.sh"
I=$OBJ/installer
OUT=${1:-$I/eclipse-installer.img}
REL=${FREEBSD_RELEASE:-15.2-RELEASE}
RDL=$DL/freebsd-$REL
URL=${FREEBSD_MIRROR:-https://download.freebsd.org/releases}/arm64/aarch64/$REL
BSDI=$SRC/usr.sbin/bsdinstall/scripts
BOOT_SLICE=384m	# boot/install.cmd reads 512 MiB: slice 1 must end before that
step() { echo "== $*"; }

[ "$(uname -p)" = aarch64 ] || { echo "run this on FreeBSD/arm64 (it compiles apfsinfo)" >&2; exit 1; }
[ "$(id -u)" = 0 ] || { echo "run this as root (sudo sh $0): it installs packages into the live root" >&2; exit 1; }
LOADER_EFI=${LOADER_EFI:-$OBJ/boot/fat/EFI/BOOT/BOOTAA64.EFI}
[ -f "$LOADER_EFI" ] || { echo "no loader.efi at $LOADER_EFI: run boot/mkimage.sh (or set LOADER_EFI)" >&2; exit 1; }
PKGS=$OBJ/pkg/base
for p in eclipse-kernel eclipse-system FreeBSD-powerd FreeBSD-bluetooth; do
	[ "$(ls "$PKGS/$p"-"${REL%-RELEASE}"[._]*.pkg 2>/dev/null | wc -l)" -eq 1 ] ||
	    { echo "no $p package for $REL in $PKGS: run tools/pkg/base.sh" >&2; exit 1; }
done
[ "$(ls "$PKGS"/speakersafetyd-*.pkg 2>/dev/null | wc -l)" -eq 1 ] ||
    { echo "no speakersafetyd package in $PKGS: run tools/pkg/base.sh" >&2; exit 1; }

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

# Both sets are the contents of the packages installed systems update with, so
# that a new install and an updated one have the same files.
step "kernel.txz: eclipse-kernel (the kernel, its modules, DRM, DT overlays)"
k=$S/kernel
mkdir -p "$k"
tar -xpf "$PKGS"/eclipse-kernel-*.pkg -C "$k" --exclude '+*'

step "eclipse.txz: eclipse-system, and this tree's programs of FreeBSD's base"
e=$S/eclipse
mkdir -p "$e/boot/firmware/apple"
tar -xpf "$PKGS"/eclipse-system-*.pkg -C "$e" --exclude '+*'
tar -xpf "$PKGS"/speakersafetyd-*.pkg -C "$e" --exclude '+*'
# bsdinstall extracts this set after base.txz, whose powerd and hccontrol
# these replace.
tar -xpf "$PKGS"/FreeBSD-powerd-*.pkg -C "$e" /usr/sbin/powerd
tar -xpf "$PKGS"/FreeBSD-bluetooth-*.pkg -C "$e" /usr/sbin/hccontrol
for f in boot/loader.conf.d/eclipse.conf usr/local/etc/pkg/repos/eclipse.conf \
    usr/local/sbin/eclipse-update usr/local/sbin/eclipse-setup-darling \
    usr/local/sbin/speakersafetyd usr/sbin/powerd usr/sbin/hccontrol \
    var/unbound/conf.d/eclipse-forward.conf; do
	[ -f "$e/$f" ] || { echo "$f is missing from the packages in $PKGS" >&2; exit 1; }
done

step "the distribution sets"
m=$S/live
d=$m/usr/freebsd-dist
mkdir -p "$d"
cp "$RDL/base.txz" "$d/"
tar -cJf "$d/kernel.txz" --uid 0 --gid 0 -C "$k" boot
# Of var only the file: with its directories, /var/unbound would become root's,
# and the resolver couldn't write there.
tar -cJf "$d/eclipse.txz" --uid 0 --gid 0 -C "$e" boot usr \
    var/unbound/conf.d/eclipse-forward.conf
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
cp -R "$k/boot/kernel" "$k/boot/dtb" "$b/boot/"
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
