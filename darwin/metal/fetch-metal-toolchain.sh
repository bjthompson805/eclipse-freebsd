#!/bin/sh
# Run in macOS (Terminal): sh fetch-metal-toolchain.sh [VOLUME]
#
# Copies Apple's Metal shader compiler (the toolchain `xcrun metal` runs)
# from this Mac's Xcode onto a volume FreeBSD can read (VOLUME, default the
# one this script is on: the transfer partition, a FAT32 partition both
# systems mount), so FreeBSD can run it natively through the Darwin layer
# (MSL -> AIR, as macOS does) for newLibraryWithSource. prepare-transfer.sh
# runs this. Nothing on macOS is changed except files written under
# VOLUME/metal-toolchain. Writes a tarball (keeps symlinks and permissions,
# which FAT32 can't) and a few text files saying what was found.
# darwin/install.sh unpacks it into
# /compat/darling/Library/Developer/Toolchains/Metal.xctoolchain.
set -u
D=${1:-$(cd "$(dirname "$0")" && pwd)}/metal-toolchain
mkdir -p "$D" || exit 1
cd "$D" || exit 1

sw_vers > sw_vers.txt 2>&1
xcode-select -p > xcode-select.txt 2>&1
xcodebuild -version > xcodebuild-version.txt 2>&1
xcrun --find metal > metal-path.txt 2>&1
xcrun --find metallib > metallib-path.txt 2>&1
xcrun metal --version > metal-version.txt 2>&1

M=$(xcrun --find metal 2>/dev/null)
if [ -z "$M" ] || [ ! -x "$M" ]; then
	echo "No Metal compiler found (see metal-path.txt)."
	echo "If Xcode is installed, the Metal toolchain may be a separate"
	echo "download: xcodebuild -downloadComponent MetalToolchain"
	echo "then run this script again."
	exit 1
fi

# The toolchain root: .../<name>.xctoolchain (or the Xcode default
# toolchain) is three levels above usr/bin/metal.
T=$(cd "$(dirname "$M")/../.." && pwd -P)
echo "$T" > toolchain-root.txt
echo "Metal compiler: $M"
echo "Toolchain root: $T"
du -sh "$T" > toolchain-size.txt 2>&1
# What the compiler binary links against (to see what the Darwin layer needs).
otool -L "$M" > metal-otool-L.txt 2>&1
file "$M" > metal-file.txt 2>&1

# The whole toolchain, as one tarball (split in 3.5 GB parts: FAT32's file
# size limit is 4 GB).
tar -C "$(dirname "$T")" -czf - "$(basename "$T")" |
    split -b 3500m - toolchain.tar.gz.part-
ls -l > listing.txt
echo "Done: $(cat toolchain-size.txt). Files in $D"
