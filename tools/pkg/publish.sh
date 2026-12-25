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
	    --notes "The pkg repository of Eclipse FreeBSD's patched packages (libdrm, libinput, Mesa, aquamarine, Hyprland). Installed systems use it through /usr/local/etc/pkg/repos/eclipse.conf; there is nothing to download by hand."
fi
# The packages first and the catalogue last, so the catalogue never names a
# package that is not there yet.
gh release upload "$TAG" --clobber $(ls | grep '\.pkg$' | grep -vx 'packagesite.pkg\|data.pkg')
gh release upload "$TAG" --clobber $(ls | grep -vx '.*\.pkg' ) packagesite.pkg data.pkg
for a in $(gh release view "$TAG" --json assets -q '.assets[].name'); do
	[ -e "$a" ] || gh release delete-asset "$TAG" "$a" -y
done
gh release view "$TAG" --json assets -q '.assets[] | "\(.size)\t\(.name)"'
