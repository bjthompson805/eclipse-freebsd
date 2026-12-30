#!/bin/sh
# Upload the repository tools/pkg/build.sh made ($OBJ/pkg/repo) to the
# GitHub release installed systems fetch it from (system/pkg/eclipse.conf):
# the release packages-15-aarch64 of this repository, made on first use and
# never marked latest, so the installer download stays the latest release.
# Assets the new repository no longer has are deleted.
#
# Usage: sh tools/pkg/publish.sh   (needs gh, logged in)
set -eu
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
. "$ROOT/tools/env.sh"
R=$OBJ/pkg/repo
TAG=packages-15-aarch64
[ -f "$R/meta.conf" ] || { echo "no repository in $R: run tools/pkg/build.sh" >&2; exit 1; }
url=$(sed -n 's/^ *url: "\(.*\)",$/\1/p' "$ROOT/system/pkg/eclipse.conf")
[ "${url##*/}" = "$TAG" ] || { echo "system/pkg/eclipse.conf does not point at $TAG" >&2; exit 1; }

cd "$R"
if ! gh release view "$TAG" > /dev/null 2>&1; then
	gh release create "$TAG" --latest=false --title "Packages for FreeBSD 15 (aarch64)" \
	    --notes "The pkg repository of Eclipse FreeBSD's patched packages (libdrm, libinput, Mesa, aquamarine, Hyprland) and its own. Installed systems use it through /usr/local/etc/pkg/repos/eclipse.conf; there is nothing to download by hand."
fi
# The packages first and the catalogue last, so the catalogue never names a
# package that is not there yet. One file per upload, each retried: on a
# slow uplink GitHub drops a stalled upload (HTTP 408), and --clobber has
# already deleted the old asset by then. A file already there at the same
# size is skipped, so a rerun picks up where a failed one stopped.
up()
{
	local f=$1 i
	for i in 1 2 3 4 5; do
		[ "$(gh release view "$TAG" --json assets \
		    -q ".assets[] | select(.name == \"$f\" and .state == \"uploaded\") | .size")" = \
		    "$(stat -f %z "$f")" ] && return 0
		gh release upload "$TAG" --clobber "$f" || echo "$f: upload failed, retrying" >&2
	done
	echo "$f could not be uploaded; run $0 again" >&2
	exit 1
}
for f in $(ls | grep '\.pkg$' | grep -vx 'packagesite.pkg\|data.pkg'); do up "$f"; done
# The catalogue always: its size can be unchanged when its contents are not.
gh release upload "$TAG" --clobber $(ls | grep -vx '.*\.pkg' ) packagesite.pkg data.pkg
for a in $(gh release view "$TAG" --json assets -q '.assets[].name'); do
	[ -e "$a" ] || gh release delete-asset "$TAG" "$a" -y
done
gh release view "$TAG" --json assets -q '.assets[] | "\(.size)\t\(.name)"'
