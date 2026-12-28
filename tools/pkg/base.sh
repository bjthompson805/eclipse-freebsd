#!/bin/sh
# Build Eclipse FreeBSD's base system packages, which installed systems
# update with pkg(8) next to FreeBSD's own base packages (the FreeBSD-base
# repository):
#
#   eclipse-kernel      the kernel, its modules and drm-kmod's in
#                       /boot/kernel, and the device tree overlays. The
#                       kernel it replaces stays in /boot/kernel.old, which
#                       the loader's menu offers.
#   eclipse-system      the M5 loader settings, services and firmware tools
#   FreeBSD-powerd      FreeBSD's packages of these names with this tree's
#   FreeBSD-bluetooth   powerd and hccontrol in them; everything else in
#                       them is FreeBSD's. The eclipse repository's priority
#                       makes pkg take these instead of FreeBSD's.
#
# The kernel has a name of its own, so that FreeBSD's kernel, which cannot
# start this Mac, never replaces it as an update: the two own the same files
# and pkg does not install both.
#
# Usage (on the Mac, not as root): sh tools/pkg/base.sh
# Needs the kernel and modules (tools/build/kbuild.sh with MODULES=1), the
# DRM modules (tools/build/drmkbuild.sh) and the overlays
# (boot/build-dtb.sh). Writes the packages to $OBJ/pkg/base.
set -eu
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
. "$ROOT/tools/env.sh"
REL=${FREEBSD_RELEASE:-15.2-RELEASE}
VER=${REL%-RELEASE}
RDL=$DL/freebsd-$REL
ABI=FreeBSD:${VER%.*}:aarch64
SITE=https://pkg.FreeBSD.org/$ABI/base_release_${VER#*.}
URL=${FREEBSD_MIRROR:-https://download.freebsd.org/releases}/arm64/aarch64/$REL
W=$OBJ/pkg/base-work
OUT=$OBJ/pkg/base
# What is added to FreeBSD's version of a package with our program in it.
REVISION=${REVISION:-1}
WWW=https://github.com/bjthompson805/eclipse-freebsd
step() { echo "== $*"; }
die() { echo "$*" >&2; exit 1; }

[ "$(uname -p)" = aarch64 ] || die "run this on the Mac (FreeBSD/arm64)"
[ "$(id -u)" != 0 ] || die "run this as a user, not root"
command -v jq > /dev/null || die "jq is missing (tools/setup-host.sh)"
grep -q "^REVISION=\"$VER\"" "$SRC/sys/conf/newvers.sh" ||
    die "freebsd/src is not FreeBSD $VER"
[ -f "$KOBJ/kernel" ] || die "no kernel at $KOBJ: run tools/build/kbuild.sh"
[ -n "$(find "$OBJ/drm-kmod" -name '*.ko' 2>/dev/null | head -1)" ] ||
    die "no DRM modules in $OBJ/drm-kmod: run tools/build/drmkbuild.sh"
ls "$OBJ"/dtb/overlays/*.dtbo > /dev/null 2>&1 ||
    die "no overlays in $OBJ/dtb/overlays: run boot/build-dtb.sh"

[ ! -d "$W" ] || chflags -R 0 "$W"
rm -rf "$W" "$OUT"
mkdir -p "$W" "$OUT" "$RDL"

# mkpkg NAME: the package from $W/NAME.ucl (its manifest), $W/NAME.plist and
# the files in $W/NAME.
mkpkg() {
	pkg create -M "$W/$1.ucl" -p "$W/$1.plist" -r "$W/$1" -o "$OUT"
}

# plist DIR: every file in DIR, owned by root, with the mode it has there.
plist() {
	(cd "$1" && find . -type f -exec stat -f '%Lp %N' {} +) | sort -k 2 |
	    while read -r mode f; do
		echo "@(root,wheel,$mode) ${f#.}"
	done
}

step "eclipse-kernel"
k=$W/eclipse-kernel
mkdir -p "$k/boot/kernel" "$k/boot/dtb/overlays"
install -m 555 "$KOBJ/kernel" "$k/boot/kernel/kernel"
find "$KOBJ/modules" -name '*.ko' -exec install -m 555 {} "$k/boot/kernel/" \;
# Next to the kernel they were built for, not in /boot/modules: the kernel
# in /boot/kernel.old keeps its own.
find "$OBJ/drm-kmod" -name '*.ko' -exec install -m 555 {} "$k/boot/kernel/" \;
kldxref "$k/boot/kernel"
install -m 444 "$OBJ"/dtb/overlays/*.dtbo "$k/boot/dtb/overlays/"
kver=$VER.$(date -u +%Y%m%d%H%M)
drm=$(find "$OBJ/drm-kmod" -name '*.ko' -exec basename {} \; | sort -u | tr '\n' ' ')
cat > "$W/eclipse-kernel.ucl" <<EOF
name = "eclipse-kernel"
version = "$kver"
origin = "base/eclipse-kernel"
comment = "Eclipse FreeBSD's kernel for Apple silicon Macs"
desc = "FreeBSD $VER's kernel with the M5 drivers, the display and GPU modules and the device tree overlays. The kernel it replaces is kept in /boot/kernel.old; the loader's menu can start it."
maintainer = "eclipse-freebsd"
www = "$WWW"
abi = "$ABI"
prefix = "/"
categories = [ base ]
licenselogic = "single"
licenses = [ BSD2CLAUSE ]
vital = true
scripts {
  pre-install = <<EOS
# Keep the kernel that is there, if it is complete, with the DRM modules it
# was installed with (the installer put them in /boot/modules).
r=\${PKG_ROOTDIR:-}
if [ -f "\$r/boot/kernel/kernel" ]; then
	rm -rf "\$r/boot/kernel.new-old"
	if cp -Rp "\$r/boot/kernel" "\$r/boot/kernel.new-old"; then
		for m in $drm; do
			[ ! -f "\$r/boot/modules/\$m" ] || [ -f "\$r/boot/kernel/\$m" ] ||
			    cp -p "\$r/boot/modules/\$m" "\$r/boot/kernel.new-old/"
		done
		kldxref "\$r/boot/kernel.new-old"
		rm -rf "\$r/boot/kernel.old"
		mv "\$r/boot/kernel.new-old" "\$r/boot/kernel.old"
	else
		rm -rf "\$r/boot/kernel.new-old"
		echo "The running kernel could not be copied to /boot/kernel.old (is /boot full?)." >&2
		exit 1
	fi
fi
EOS
  post-install = <<EOS
# The DRM modules of an installer's /boot/modules belong to the old kernel.
r=\${PKG_ROOTDIR:-}
for m in $drm; do
	rm -f "\$r/boot/modules/\$m"
done
[ ! -d "\$r/boot/modules" ] || kldxref "\$r/boot/modules"
# pkg keeps files it did not install itself as *.pkgsave: the installer's
# kernel, which /boot/kernel.old has.
find "\$r/boot/kernel" "\$r/boot/dtb/overlays" -name '*.pkgsave' -delete
EOS
}
EOF
plist "$k" > "$W/eclipse-kernel.plist"
mkpkg eclipse-kernel

step "eclipse-system"
e=$W/eclipse-system
mkdir -p "$e/boot/loader.conf.d" "$e/usr/local/etc/rc.d" "$e/usr/local/sbin" \
    "$e/usr/local/etc/pkg/repos" "$e/usr/local/etc/pkg/keys"
install -m 644 "$ROOT/system/loader.conf" "$e/boot/loader.conf.d/eclipse.conf"
install -m 644 "$ROOT/system/pkg/eclipse.conf" "$e/usr/local/etc/pkg/repos/"
install -m 644 "$ROOT/system/pkg/eclipse.pub" "$e/usr/local/etc/pkg/keys/"
install -m 555 "$ROOT"/system/rc.d/* "$e/usr/local/etc/rc.d/"
cc -O2 -Wall -o "$e/usr/local/sbin/eclipsefw" "$ROOT/tools/installer/eclipsefw.c" \
    -lfetch -lz -lcrypto
install -m 555 "$ROOT/system/eclipse-firmware" "$ROOT/system/eclipse-update" "$e/usr/local/sbin/"
cat > "$W/eclipse-system.ucl" <<EOF
name = "eclipse-system"
version = "$kver"
origin = "base/eclipse-system"
comment = "Eclipse FreeBSD's settings, services and firmware tools"
desc = "The M5 loader settings (/boot/loader.conf.d/eclipse.conf), the n1w0, darwin and eclipse_firmware services, eclipse-firmware, eclipse-update, and the eclipse pkg repository."
maintainer = "eclipse-freebsd"
www = "$WWW"
abi = "$ABI"
prefix = "/"
categories = [ base ]
licenselogic = "single"
licenses = [ BSD2CLAUSE ]
vital = true
deps { eclipse-kernel { origin = "base/eclipse-kernel", version = "$kver" } }
scripts {
  post-install = <<EOS
# Over the installer's files, which no package owned, pkg keeps those as
# *.pkgsave. The settings go back, with the user's changes (later versions
# are merged with them); the rest are old copies, and rc(8) would run the
# services' as well.
r=\${PKG_ROOTDIR:-}
for f in boot/loader.conf.d/eclipse.conf usr/local/etc/pkg/repos/eclipse.conf; do
	[ ! -f "\$r/\$f.pkgsave" ] || mv "\$r/\$f.pkgsave" "\$r/\$f"
done
for f in $(cd "$e" && find usr/local/etc/rc.d usr/local/sbin usr/local/etc/pkg/keys -type f | tr '\n' ' '); do
	rm -f "\$r/\$f.pkgsave"
done
EOS
}
EOF
# The settings are the user's to change: pkg merges or keeps them (@config).
plist "$e" | sed -E 's,^@\(([^)]*)\) (/boot/loader\.conf\.d/.*|/usr/local/etc/pkg/repos/.*)$,@config(\1) \2,' \
    > "$W/eclipse-system.plist"
mkpkg eclipse-system

step "FreeBSD $VER's base set, to build against"
for f in MANIFEST base.txz; do
	[ -f "$RDL/$f" ] || fetch -q -o "$RDL/$f" "$URL/$f"
done
want=$(awk '$1 == "base.txz" { print $2 }' "$RDL/MANIFEST")
[ "$(sha256 -q "$RDL/base.txz")" = "$want" ] || die "base.txz: checksum mismatch"
sys=$W/sysroot
mkdir -p "$sys"
tar -xf "$RDL/base.txz" -C "$sys" ./usr/include ./usr/lib ./lib
fetch -q -o "$W/packagesite.pkg" "$SITE/packagesite.pkg"
tar -xf "$W/packagesite.pkg" -C "$W" packagesite.yaml

# repack NAME PROGRAM DIRECTORY LIBS: FreeBSD's package NAME with
# /usr/sbin/PROGRAM built from this tree's DIRECTORY.
repack() {
	local name=$1 prog=$2 dir=$SRC/$3 libs=$4 sum path v
	step "$name with this tree's $prog"
	jq -r --arg n "$name" 'select(.name == $n) | "\(.sum) \(.repopath)"' \
	    "$W/packagesite.yaml" > "$W/$name.entry"
	read -r sum path < "$W/$name.entry" || die "no $name in $SITE"
	fetch -q -o "$W/$name.orig.pkg" "$SITE/${path#./}"
	[ "$(sha256 -q "$W/$name.orig.pkg")" = "$sum" ] || die "$name: checksum mismatch"
	mkdir -p "$W/$name"
	tar -xpf "$W/$name.orig.pkg" -C "$W/$name" --exclude '+*'
	tar -xOf "$W/$name.orig.pkg" +MANIFEST > "$W/$name.json"
	[ -f "$W/$name/usr/sbin/$prog" ] || die "$name has no $prog"
	# shellcheck disable=SC2046,SC2086
	(cd "$dir" && cc --sysroot="$sys" -O2 -pipe -fPIE -pie -fstack-protector-strong \
	    -Wl,-zrelro -o "$W/$prog" $(make -V SRCS:M*.c) $libs)
	strip "$W/$prog"
	chmod u+w "$W/$name/usr/sbin/$prog"
	install -m 555 "$W/$prog" "$W/$name/usr/sbin/$prog"
	v=$(jq -r .version "$W/$name.json")
	# Without FreeBSD_version: pkg on an older release refuses a whole
	# repository for one package marked with a newer one.
	jq --arg v "${v}_$REVISION" '
	    del(.files, .directories, .config, .flatsize, .annotations.FreeBSD_version)
	    | .version = $v | .comment += " (Eclipse FreeBSD)"' \
	    "$W/$name.json" > "$W/$name.ucl"
	jq -r '(.config // []) as $c | .files | to_entries[]
	    | (.key as $k | if ($c | index($k)) then "@config" else "@" end)
	      + "(\(.value.uname // "root"),\(.value.gname // "wheel"),\(.value.perm // "")) \(.key)"' \
	    "$W/$name.json" > "$W/$name.plist"
	jq -r '.directories // {} | keys[] | "@dir \(.)"' "$W/$name.json" >> "$W/$name.plist"
	mkpkg "$name"
}
repack FreeBSD-powerd powerd usr.sbin/powerd -lutil
repack FreeBSD-bluetooth hccontrol usr.sbin/bluetooth/hccontrol -lbluetooth

step "the packages, in $OUT"
for f in "$OUT"/*.pkg; do
	pkg query -F "$f" '%n-%v	%sh'
done
