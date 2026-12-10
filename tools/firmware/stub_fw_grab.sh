#!/bin/sh
# Runs ON the Mac (main macOS):
#   ssh you@<mac> PB=<stub Preboot volume> sh -s < tools/firmware/stub_fw_grab.sh > dl/macos27/stub-fw.tar
# Copies the stub container's (Preboot, read-only) usr/standalone/firmware of every boot set
# (SPTM, TXM, ExclaveOS, trust caches, …) needed to run its macOS 27 under the m1n1 hypervisor.
: "${PB:?set PB to the stub Preboot volume (diskutil apfs list)}"; M=/tmp/stubpb
mkdir -p $M; diskutil mount readOnly -mountPoint $M $PB >/dev/null 2>&1
cd $M && tar cf - */boot/*/usr/standalone/firmware */boot/active 2>/dev/null
cd /; diskutil unmount $M >/dev/null 2>&1
