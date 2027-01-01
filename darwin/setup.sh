#!/bin/sh
# The Darwin layer, from a fresh system to installed: run as the user who
# will run Darling (it uses sudo where it must).
#
#   sh darwin/setup.sh TRANSFER
#
# TRANSFER is the transfer partition, the FAT32 partition macOS and FreeBSD
# both mount: its device, FAT label or mount point. It's the only
# per-machine input: in macOS, fetch-firmware-macos-metal.sh copies that Mac's macOS
# (for the Apple root) and Xcode's Metal compiler (optional) onto it. If it
# isn't prepared yet, this puts that script on it, says what to run in
# macOS, and stops; run this again afterwards.
#
# Then, in order (darwin/build.sh's stages; each is quick when done
# already):
#   1. mach.ko and darwin.ko, loaded (the build runs Darwin programs)
#   2. Mesa's host tools (graphics/build-mesa.sh host), if missing
#   3. on a machine with no Darling root yet: Darling's command-line
#      component, installed (the host libraries link against an installed
#      Darling root)
#   4. the host libraries, Mesa for Darwin (Indium) and the GUI frameworks
#   5. darwin/install.sh: the Darling root (/compat/darling), Apple's
#      Metal compiler into it, the Apple root (/compat/apple, if it isn't
#      there yet) and the darwin service
#   6. the Apple root's display programs, built against that root and
#      installed (darwin/build.sh pvgpu, darwin/install.sh -g)
# Needs the build tools (tools/setup-host.sh) and a kernel with mach.ko and
# darwin.ko. DARLING_ROOT=dir installs Darling into dir instead.
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
. "$ROOT/tools/env.sh"
DARWIN_DIR=$ROOT/darwin
. "$DARWIN_DIR/transfer.sh"
t=${1:-}
[ -n "$t" ] || { echo "usage: sh darwin/setup.sh TRANSFER" >&2; exit 2; }
[ "$(id -u)" != 0 ] ||
    { echo "run as the user who will run Darling (not root): it uses sudo" >&2; exit 1; }
command -v clang19 > /dev/null && command -v ld64.lld19 > /dev/null ||
    { echo "the build tools are missing: run tools/setup-host.sh first" >&2; exit 1; }
step() { echo "== $(date +%T) $*"; }

# the transfer partition first: everything after it takes a while
transfer_open "$t"
if ! transfer_prepared; then
	transfer_put_scripts
	transfer_close
	exit 1
fi
echo "transfer partition: macOS" \
    "$(awk '/ProductVersion|BuildVersion/ { printf "%s ", $2 }' "$TRANSFER/macos-system/sw_vers.txt")" \
    "$(transfer_has_metal && echo '+ Metal compiler' || echo '(no Metal compiler)')"
transfer_close

step "mach.ko and darwin.ko"
kldstat -q -n mach.ko || sudo kldload mach.ko
kldstat -q -n darwin.ko || sudo kldload darwin.ko

if [ ! -f "$MESA_HOST/build.ninja" ]; then
	step "Mesa's host tools"
	sh "$ROOT/graphics/build-mesa.sh" host
fi

# Only a machine with no Darling root yet needs the command-line component
# built and installed on its own first (the host libraries link against an
# installed root). Otherwise it's skipped: building it switches the build's
# configuration to that component alone, and the gui stage switches it back,
# which relinks hundreds of targets for nothing.
if [ ! -e "$DARLING_ROOT/usr/lib/libSystem.B.dylib" ]; then
	step "Darling's command-line component (no Darling root yet)"
	sh "$DARWIN_DIR/build.sh" cli
	sudo env DARLING_ROOT="$DARLING_ROOT" sh "$DARWIN_DIR/install.sh" -r "$t"
fi

step "the host libraries, Mesa for Darwin, the GUI frameworks"
sh "$DARWIN_DIR/build.sh" native mesa gui

step "install"
sudo env DARLING_ROOT="$DARLING_ROOT" sh "$DARWIN_DIR/install.sh" "$t"

step "the Apple root's display: darwin-display-host and eclipse-darwin-display-agent"
sh "$DARWIN_DIR/build.sh" pvgpu
sudo sh "$DARWIN_DIR/install.sh" -g
step "done"
if service darwin status > /dev/null 2>&1; then
	echo "The darwin service is running the earlier root:" \
	    "sudo service darwin restart"
fi
