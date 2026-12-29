#!/bin/sh
# A complete Darling root from darwin/build.sh's build, in DIR (made new):
# Darling's own install, and the Mach-O host libraries and Indium in
# usr/lib/native. Nothing of Apple's is in it (its Metal compiler comes from
# the user's own Mac: transfer.sh). darwin/install.sh copies it over the
# installed root, tools/pkg/darling.sh makes the eclipse-darling package.
#
# Usage: sh darwin/stage.sh DIR
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
. "$ROOT/tools/env.sh"
dir=${1:?usage: stage.sh DIR}
[ -f "$DARLING_BUILD/build.ninja" ] ||
    { echo "no Darling build in $DARLING_BUILD: run darwin/setup.sh (or darwin/build.sh)" >&2; exit 1; }

rm -rf "$dir" "$dir.dest"
DESTDIR=$dir.dest ninja -C "$DARLING_BUILD" install > "$LOGS/darling-install.txt" 2>&1 ||
    { tail -30 "$LOGS/darling-install.txt"; exit 1; }
mv "$dir.dest/usr/local/libexec/darling" "$dir"
rm -rf "$dir.dest"
# The darwin service mounts the host's /tmp there, and makes the directory:
# from here it would set /tmp's own owner and mode.
rmdir "$dir/private/tmp"
if [ -d "$NATIVE_STAGE/usr/lib/native" ]; then
	mkdir -p "$dir/usr/lib/native"
	(cd "$NATIVE_STAGE/usr/lib/native" && find . -name '*.dylib' | tar -cf - -T -) |
	    (cd "$dir/usr/lib/native" && tar -xpf -)
fi
