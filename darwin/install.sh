#!/bin/sh
# Install the Darwin layer's roots and service, as root (sudo), from
# darwin/build.sh's build and the transfer partition:
#   - the Darling root, $DARLING_ROOT (/compat/darling): Darling's install
#     (DESTDIR install, then copied over the root: files only added or
#     replaced, never deleted), the Mach-O host libraries and Indium into
#     usr/lib/native, Apple's Metal compiler from the transfer partition
#     (if it has one) into Library/Developer/Toolchains, and launchd's
#     overrides (memberd disabled: it must run as root and respawns forever
#     as the user)
#   - the Apple root, /compat/apple, from the transfer partition's macOS
#     (darwin/apple/mkroot.sh), if it isn't there yet
#   - the darwin rc.d service (system/rc.d/darwin) and its rc.conf lines
#
# Usage: sudo sh darwin/install.sh TRANSFER | -r [TRANSFER] | -g
#   TRANSFER  the transfer partition, the FAT32 partition macOS's
#             fetch-firmware-macos-metal.sh filled: its device, FAT label or mount
#             point (darwin/transfer.sh). It's the only thing that differs
#             from one machine to the next. If it isn't prepared yet, the
#             script for macOS is put on it, and how to run it is printed.
#   -r        the Darling root only, into $DARLING_ROOT (set it for a
#             scratch root, e.g. to check that a fresh install matches
#             /compat/darling): no Apple root, service or rc.conf lines.
#             TRANSFER is optional here: it only brings Apple's Metal
#             compiler (without it, one already installed stays)
#   -g        (no TRANSFER) only the Apple root's display programs,
#             darwin-display-host and eclipse-darwin-display-agent (darwin/build.sh pvgpu), and the
#             service's script: they are built after the root they link
#             against is installed
# launchd runs as the user who ran sudo ($SUDO_USER; DARWIN_USER=name to
# choose another). darwin/setup.sh does the whole install, builds included.
#
# This is for developing the layer. Installed systems use the packages
# (tools/pkg/darling.sh) with eclipse-setup-darling and
# eclipse-setup-apple-desktop.
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
. "$ROOT/tools/env.sh"
DARWIN_DIR=$ROOT/darwin
. "$DARWIN_DIR/transfer.sh"
root_only=false
if [ "${1:-}" = -r ]; then
	root_only=true
	shift
fi
# The Apple root's display programs (darwin/build.sh pvgpu), if built, into
# the service's darwin_libexec: rc.d/darwin copies eclipse-darwin-display-agent into the
# Apple root from there, and darwin-display-host is run from there.
install_pvgpu() {
	local d p

	d=$(sysrc -n darwin_libexec 2>/dev/null || echo /usr/local/libexec/darwin)
	for p in darwin-display-host eclipse-darwin-display-agent; do
		[ -x "$DARWIN_DIR/pvgpu/$p" ] || continue
		mkdir -p "$d"
		install -m 555 "$DARWIN_DIR/pvgpu/$p" "$d/$p"
		echo "== $d/$p"
	done
	# darwin-video-host: apple-open runs it from there
	if [ -x "$DARWIN_DIR/pvvideo/darwin-video-host" ]; then
		mkdir -p "$d"
		install -m 555 "$DARWIN_DIR/pvvideo/darwin-video-host" "$d/darwin-video-host"
		echo "== $d/darwin-video-host"
	fi
	# darwin-fairplay-host: the same
	if [ -x "$DARWIN_DIR/fairplay/darwin-fairplay-host" ]; then
		mkdir -p "$d"
		install -m 555 "$DARWIN_DIR/fairplay/darwin-fairplay-host" "$d/darwin-fairplay-host"
		echo "== $d/darwin-fairplay-host"
	fi
	# sepctl: the service starts the Secure Enclave's driver with it
	if [ -x "$ROOT/tools/sep/sepctl" ]; then
		mkdir -p "$d"
		install -m 555 "$ROOT/tools/sep/sepctl" "$d/sepctl"
		echo "== $d/sepctl"
	fi
	# apple-open: the service's daemon, and the user's commands (apple-open
	# and apple-desktop, the whole desktop: the same program)
	if [ -x "$DARWIN_DIR/apple/apple-open" ]; then
		mkdir -p "$d"
		install -m 555 "$DARWIN_DIR/apple/apple-open" "$d/apple-open"
		ln -sf "$d/apple-open" /usr/local/bin/apple-open
		ln -sf "$d/apple-open" /usr/local/bin/apple-desktop
		echo "== $d/apple-open (/usr/local/bin/apple-open, apple-desktop)"
	fi
}
if [ "${1:-}" = -g ]; then
	[ "$(id -u)" = 0 ] || { echo "run as root (sudo)" >&2; exit 1; }
	install_pvgpu
	install -m 555 "$ROOT/system/rc.d/darwin" /usr/local/etc/rc.d/darwin
	exit 0
fi
# (-r: TRANSFER is optional; it only brings the Metal compiler)
$root_only || [ -n "${1:-}" ] ||
    { echo "usage: sudo sh darwin/install.sh TRANSFER | -r [TRANSFER] | -g" >&2; exit 2; }
[ "$(id -u)" = 0 ] || { echo "run as root (sudo)" >&2; exit 1; }
user=${DARWIN_USER:-${SUDO_USER:-}}
[ -n "$user" ] && [ "$user" != root ] ||
    { echo "who runs Darling? run with sudo as that user, or set DARWIN_USER" >&2; exit 1; }
id "$user" > /dev/null
[ -f "$DARLING_BUILD/build.ninja" ] ||
    { echo "no Darling build in $DARLING_BUILD: run darwin/setup.sh (or darwin/build.sh)" >&2; exit 1; }

have_transfer=false
if [ -n "${1:-}" ]; then
	transfer_open "$1"
	trap transfer_close EXIT
	have_transfer=true
fi
if ! $root_only && ! transfer_prepared; then
	transfer_put_scripts
	exit 1
fi

echo "== the Darling root, $DARLING_ROOT"
stage=$OBJ/darling-stage
sh "$DARWIN_DIR/stage.sh" "$stage"
mkdir -p "$DARLING_ROOT"
(cd "$stage" && tar -cf - .) | (cd "$DARLING_ROOT" && tar -xpf -)
[ -d "$DARLING_ROOT/private/tmp" ] ||
    install -d -o root -g wheel -m 1777 "$DARLING_ROOT/private/tmp"
# The developer folder's link: some programs (Claude Code) read it to see if
# /usr/bin's tools, git for one, are usable. One that is there is the user's
# choice (xcode-select -s). tools/pkg/darling.sh does the same.
link=$DARLING_ROOT/private/var/db/xcode_select_link
[ -L "$link" ] || ln -s /Library/Developer/DarlingCLT "$link"

# Apple's Metal compiler, which -newLibraryWithSource: runs.
if ! $have_transfer; then
	# (-r without TRANSFER: the root's own, if it has one, stays)
	if [ -d "$DARLING_ROOT/Library/Developer/Toolchains/Metal.xctoolchain" ]; then
		echo "== Apple's Metal compiler: the one installed stays (no transfer partition given)"
	else
		echo "== no Metal compiler (no transfer partition given):" \
		    "-newLibraryWithSource: won't work (compiled .metallib files do)"
	fi
elif transfer_has_metal; then
	echo "== Apple's Metal compiler, from the transfer partition"
	transfer_install_metal "$DARLING_ROOT"
else
	echo "== no Metal compiler on the transfer partition:" \
	    "-newLibraryWithSource: won't work (compiled .metallib files do)"
fi

# launchd runs as the user, so its database is the user's.
db=$DARLING_ROOT/private/var/db/launchd.db
mkdir -p "$db/com.apple.launchd"
[ -f "$db/com.apple.launchd/overrides.plist" ] ||
    cp "$ROOT/darwin/root/private/var/db/launchd.db/com.apple.launchd/overrides.plist" \
	"$db/com.apple.launchd/"
chown -R "$user:$(id -gn "$user")" "$db"
chmod 600 "$db/com.apple.launchd/overrides.plist"

if $root_only; then
	echo "== Darling root in $DARLING_ROOT (root only: no service installed)"
	exit 0
fi

apple=$(sysrc -n darwin_apple_root 2>/dev/null || echo /compat/apple)
if [ -e "$apple" ]; then
	echo "== the Apple root, $apple: there already (move it away to make it again)"
else
	echo "== the Apple root, $apple, from the transfer partition's macOS"
	sh "$DARWIN_DIR/apple/mkroot.sh" "$TRANSFER" "$apple"
fi

install_pvgpu
install -m 555 "$ROOT/system/rc.d/darwin" /usr/local/etc/rc.d/darwin
sysrc darwin_enable=YES darwin_user="$user" > /dev/null
echo "== installed. Start Darling with: sudo service darwin start"
echo "   The Apple root (macOS's own userland, in a jail) is optional:"
echo "   sudo sysrc darwin_apple_enable=YES; sudo service darwin apple_start"
