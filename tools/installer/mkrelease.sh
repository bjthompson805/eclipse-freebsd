#!/bin/sh
# Package the download new users start from (tools/installer/README.txt):
# one zip with the boot object, the installer image, and the macOS script
# that copies the Mac's firmware (and, for the Darwin layer, its macOS and
# Metal compiler) to the transfer partition.
#
# Usage: mkrelease.sh NAME   (writes $OBJ/release/NAME.zip)
# Needs boot/mkimage.sh's $OBJ/boot/eclipse-boot.bin and mkinstaller.sh's
# $OBJ/installer/eclipse-installer.img (BOOT_BIN and INSTALLER_IMG override).
set -eu
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
. "$ROOT/tools/env.sh"
name=${1:?usage: mkrelease.sh NAME}
sh "$ROOT/tools/check-versions.sh"
BOOT_BIN=${BOOT_BIN:-$OBJ/boot/eclipse-boot.bin}
INSTALLER_IMG=${INSTALLER_IMG:-$OBJ/installer/eclipse-installer.img}
for f in "$BOOT_BIN" "$INSTALLER_IMG"; do
	[ -f "$f" ] || { echo "$f is missing" >&2; exit 1; }
done

R=$OBJ/release/$name
rm -rf "$R" "$R.zip"
mkdir -p "$R"
cp "$BOOT_BIN" "$R/eclipse-boot.bin"
cp "$INSTALLER_IMG" "$R/eclipse-installer.img"
cp "$ROOT/tools/fetch-firmware-macos-metal.sh" "$ROOT/tools/installer/README.txt" "$R/"
(cd "$R" && sha256 eclipse-boot.bin eclipse-installer.img \
    fetch-firmware-macos-metal.sh > SHA256)
# bsdtar writes zip; the files are stored at the top level of the archive.
tar -a -c -f "$R.zip" -C "$R" README.txt SHA256 eclipse-boot.bin \
    eclipse-installer.img fetch-firmware-macos-metal.sh
ls -l "$R.zip"
sha256 "$R.zip"
