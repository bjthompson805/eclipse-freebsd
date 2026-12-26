#!/bin/sh
# The live image's desktop (tools/installer/mkinstaller.sh runs it, as root,
# on the live root it is building): the recovery user, who logs in by itself
# on the first console into Hyprland; eclipse-shell, set up for that user by
# its own install.sh (--image: its desktop, with the setup's recommended
# answers), from FreeBSD's quarterly packages and Eclipse's own repository
# (system/pkg); what the live system adds (the browser, its session); and
# what the image does not need trimmed away.
#
# Usage: desktop.sh LIVE_ROOT
#   ECLIPSE_SHELL  the eclipse-shell checkout (default ~/code/eclipse-shell
#                  of the user running sudo); its HEAD is built
#   ECLIPSE_PARTITIONS  the eclipse-partitions checkout (default
#                  ~/code/eclipse-partitions); its working tree is built
#   PKG_CACHE      where downloaded packages are kept between builds
#                  (default $DL/pkg-cache)
set -eu
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
. "$ROOT/tools/env.sh"
m=${1:?usage: desktop.sh LIVE_ROOT}
L=$ROOT/tools/installer/live
user_home=$(eval echo "~${SUDO_USER:-$(id -un)}")
ESHELL=${ECLIPSE_SHELL:-$user_home/code/eclipse-shell}
EPARTS=${ECLIPSE_PARTITIONS:-$user_home/code/eclipse-partitions}
PKG_CACHE=${PKG_CACHE:-$DL/pkg-cache}
step() { echo "== $*"; }

[ "$(id -u)" = 0 ] || { echo "desktop.sh runs as root" >&2; exit 1; }
[ -d "$ESHELL/.git" ] || { echo "no eclipse-shell checkout at $ESHELL (set ECLIPSE_SHELL)" >&2; exit 1; }
[ -f "$EPARTS/Cargo.lock" ] || { echo "no eclipse-partitions checkout at $EPARTS (set ECLIPSE_PARTITIONS)" >&2; exit 1; }

# What the live system adds to eclipse-shell's desktop (install.sh installs
# that): sudo, which install.sh runs its root steps with, pkg, which it runs
# in the image and the installer runs for the new system's packages, seats
# for Hyprland, the GTK portal, and the browser.
PACKAGES="sudo pkg seatd xdg-desktop-portal-gtk chromium"
# Only for install.sh, which builds markdown-writer from git; removed
# after, with the build tools install.sh installs (rust, pkgconf).
BUILD_PACKAGES="git"

mounted=
cleanup()
{
	for d in $mounted; do
		umount "$d" 2>/dev/null || :
	done
	rm -f "$m/etc/resolv.conf"
}
trap cleanup EXIT
mkdir -p "$PKG_CACHE" "$m/var/cache/pkg"
mount -t devfs devfs "$m/dev" && mounted="$m/dev $mounted"
mount -t nullfs "$PKG_CACHE" "$m/var/cache/pkg" && mounted="$m/var/cache/pkg $mounted"
cp /etc/resolv.conf "$m/etc/resolv.conf"
pkgc() { env ASSUME_ALWAYS_YES=yes IGNORE_OSVERSION=yes pkg -c "$m" "$@"; }

step "the live system's packages (FreeBSD quarterly, Eclipse's repository)"
# The repositories an install has: base's FreeBSD.conf (quarterly) and
# eclipse.txz's eclipse.conf.
pkgc update -q
pkgc install -q $PACKAGES $BUILD_PACKAGES

step "the recovery user"
pw -R "$m" groupadd video 2>/dev/null || :
pw -R "$m" useradd recovery -c "Eclipse FreeBSD live" -m -s /bin/sh -G wheel,video,operator -w none
u=$m/usr/local
printf 'recovery ALL=(ALL:ALL) NOPASSWD: ALL\n' > "$u/etc/sudoers.d/recovery"
chmod 440 "$u/etc/sudoers.d/recovery"
h=$m/home/recovery

step "eclipse-shell, from $ESHELL ($(git -C "$ESHELL" rev-parse --short HEAD)), by its install.sh --image"
# Its HEAD, as the recovery user: install.sh sets up that user's desktop
# (packages, ~/.local/bin/eclipse-shell, its Hyprland config, cursor theme
# and fonts) and, through sudo, the root helper and session settings.
b=$m/tmp/eclipse-shell
rm -rf "$b"
mkdir -p "$b/src"
git -C "$ESHELL" archive HEAD | tar -xf - -C "$b/src"
chroot "$m" chown -R recovery:recovery /tmp/eclipse-shell
chroot "$m" su -m recovery -c 'env -i HOME=/home/recovery USER=recovery LOGNAME=recovery \
    SHELL=/bin/sh PATH=/sbin:/bin:/usr/sbin:/usr/bin:/usr/local/sbin:/usr/local/bin \
    CARGO_HOME=/tmp/eclipse-shell/cargo sh /tmp/eclipse-shell/src/install.sh --image' < /dev/null
[ -x "$h/.local/bin/eclipse-shell" ] || { echo "install.sh --image installed no eclipse-shell" >&2; exit 1; }
rm -rf "$b"

step "the graphical installer (src/eclipse-installer)"
# Built with the Rust install.sh brought, before it goes.
gi=$m/tmp/eclipse-installer
rm -rf "$gi"
mkdir -p "$gi"
tar -cf - -C "$ROOT/src" --exclude target eclipse-installer | tar -xf - -C "$gi"
chroot "$m" env HOME=/tmp/eclipse-installer CARGO_HOME=/tmp/eclipse-installer/cargo \
    cargo build --quiet --release --locked --manifest-path /tmp/eclipse-installer/eclipse-installer/Cargo.toml \
    --target-dir /tmp/eclipse-installer/target
install -m 755 "$gi/target/release/eclipse-installer" "$u/bin/eclipse-installer"
install -m 644 "$gi/eclipse-installer/data/io.github.bjthompson805.EclipseInstaller.desktop" "$u/share/applications/"
rm -rf "$gi"

step "the partition manager, from $EPARTS"
# Its working tree, as the graphical installer's (its own repository).
pm=$m/tmp/eclipse-partitions
rm -rf "$pm"
mkdir -p "$pm"
tar -cf - -C "$(dirname "$EPARTS")" --exclude target --exclude .git "$(basename "$EPARTS")" | tar -xf - -C "$pm"
chroot "$m" env HOME=/tmp/eclipse-partitions CARGO_HOME=/tmp/eclipse-partitions/cargo \
    cargo build --quiet --release --locked --manifest-path "/tmp/eclipse-partitions/$(basename "$EPARTS")/Cargo.toml" \
    --target-dir /tmp/eclipse-partitions/target
install -m 755 "$pm/target/release/eclipse-partitions" "$u/bin/eclipse-partitions"
install -o root -g wheel -m 755 "$pm/target/release/eclipse-partitions-helper" "$u/libexec/eclipse-partitions-helper"
install -m 644 "$pm/$(basename "$EPARTS")/data/io.github.bjthompson805.EclipsePartitions.desktop" "$u/share/applications/"
rm -rf "$pm"

pkgc delete -q $BUILD_PACKAGES rust pkgconf
pkgc autoremove -q

step "what the image does not need"
# The root is read-only and never upgraded with pkg, so files no program
# uses can go though their packages stay registered: toolchains other
# packages list as dependencies (llvm19 is there for its OpenMP runtime,
# gcc14 for its runtime libraries), headers, static libraries,
# documentation, Python's numpy (Imath's bindings), and the Nerd Font
# variants eclipse-shell does not use. mkinstaller.sh's check-elf.sh then
# makes sure every program still finds its libraries.
u=$m/usr/local
# The toolchains, by their own file lists: llvm19 keeps its OpenMP runtime,
# gcc14 its shared libraries, binutils nothing.
{
	pkgc query '%Fp' llvm19 | grep -v '/libomp[^/]*$'
	pkgc query '%Fp' gcc14 | grep -v '/lib/gcc14/[^/]*\.so[^/]*$'
	pkgc query '%Fp' binutils
} 2>/dev/null | sed "s|^|$m|" | xargs rm -f
find "$u/llvm19" "$u/lib/gcc14" "$u/libexec/gcc14" "$u/lib/gcc" -type d -empty -delete 2>/dev/null || :
rm -rf "$u"/include "$u"/share/doc "$u"/share/gtk-doc "$u"/share/man "$u"/share/info \
    "$u"/share/xsl "$u"/share/examples \
    "$u"/lib/python3.12/site-packages/numpy "$u"/lib/python3.12/test
find "$u/lib" -name '*.a' -delete
find "$u/share/fonts" -name 'JetBrainsMonoNL*' -delete
find "$u/share/fonts" -name 'JetBrainsMonoNerdFontMono-*' -delete
find "$u/share/fonts" -name 'JetBrainsMonoNerdFontPropo-*' -delete

step "the recovery user's session"
# Logs in by itself on the first console; ~/.profile starts the session.
# Its own gettytab entry: base's "autologin" logs in root.
printf '\n# The live image: the recovery user logs in by itself (mkinstaller.sh)\neclipse-live:\\\n\t:al=recovery:tc=Pc:\n' >> "$m/etc/gettytab"
sed -i '' -E 's|^ttyv0([[:space:]]+)"/usr/libexec/getty Pc"|ttyv0\1"/usr/libexec/getty eclipse-live"|' "$m/etc/ttys"
grep -q 'getty eclipse-live' "$m/etc/ttys" || { echo "ttyv0 not found in /etc/ttys" >&2; exit 1; }
[ "$(grep -c '^eclipse-live:' "$m/etc/gettytab")" = 1 ] ||
    { echo "gettytab: eclipse-live is not a single entry" >&2; exit 1; }
install -m 555 "$L/eclipse-live-session" "$u/libexec/eclipse-live-session"
cat >> "$h/.profile" <<'EOF'

# The live image: the desktop on the first console (eclipse-live-session);
# not in the shells it opens.
if [ "$(tty)" = /dev/ttyv0 ] && [ -z "${WAYLAND_DISPLAY:-}" ] &&
    [ -z "${ECLIPSE_LIVE_SESSION:-}" ]; then
	exec /usr/local/libexec/eclipse-live-session
fi
EOF
# The Hyprland config install.sh wrote (Hyprland's own, with foot, Nautilus
# and eclipse-shell), with the panel's scale and the live session's
# settings (eclipse_live.lua: the theme, GTK's renderer, the browser key).
c=$h/.config/hypr/hyprland.lua
grep -q 'require("eclipse_shell")' "$c" || { echo "$c: install.sh did not start eclipse-shell" >&2; exit 1; }
grep -qE '^[[:space:]]*scale[[:space:]]*=[[:space:]]*"auto"' "$c" || { echo "$c: no scale line" >&2; exit 1; }
sed -i '' -E 's/^([[:space:]]*scale[[:space:]]*=[[:space:]]*)"auto"/\1"1.6"/' "$c"
printf '\n-- the live image (tools/installer/desktop.sh)\nrequire("eclipse_live")\n' >> "$c"
install -m 644 "$L/hypr/eclipse_live.lua" "$h/.config/hypr/"
# Hyprland does not make ~/.cache itself (its crash reports go there), and
# without it stops as it starts.
mkdir -p "$h/.cache"
chroot "$m" chown -R recovery:recovery /home/recovery

step "the system's settings"
install -m 644 "$L/rc.conf" "$m/etc/rc.conf"
chroot "$m" fc-cache -s > /dev/null 2>&1 || :
