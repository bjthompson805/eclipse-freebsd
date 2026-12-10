#!/bin/sh
# Runs ON the Mac (main macOS) via:
#   ssh you@<mac> SYS=<stub System volume> PB=<stub Preboot volume> sh -s \
#       < tools/firmware/stub_kc_grab.sh > dl/macos27/stub-grab.tgz
# Copies the stub container's kernelcache(s), boot objects listing and macOS version.
# Read-only: mounts the stub's Preboot/System volumes read-only, writes only under /tmp.
G=/tmp/stubgrab; rm -rf $G; mkdir -p $G
diskutil list > $G/diskutil-list.txt 2>&1
diskutil apfs list > $G/apfs-list.txt 2>&1
# Stub container: SYS and PB name its System and Preboot volumes (device or
# volume UUID, from `diskutil apfs list`), e.g. SYS=disk4s3 PB=disk4s4.
: "${SYS:?set SYS to the stub System volume}" "${PB:?set PB to the stub Preboot volume}"
echo "stub system volume: $SYS preboot: $PB" > $G/stub.txt
mkdir -p /tmp/stubpb /tmp/stubsys
diskutil mount readOnly -mountPoint /tmp/stubpb $PB >> $G/stub.txt 2>&1
diskutil mount readOnly -mountPoint /tmp/stubsys $SYS >> $G/stub.txt 2>&1
find /tmp/stubpb -maxdepth 6 -path '*boot*' -ls > $G/preboot-boot-ls.txt 2>&1
for f in /tmp/stubpb/*/boot/*/System/Library/Caches/com.apple.kernelcaches/*; do
  [ -f "$f" ] && cp "$f" $G/$(echo "$f" | sed 's|/tmp/stubpb/||; s|/|_|g')
done
cp /tmp/stubsys/System/Library/CoreServices/SystemVersion.plist $G/ 2>/dev/null
plutil -p $G/SystemVersion.plist > $G/swvers.txt 2>&1
diskutil unmount /tmp/stubpb >/dev/null 2>&1; diskutil unmount /tmp/stubsys >/dev/null 2>&1
cd /tmp && tar czf - stubgrab
