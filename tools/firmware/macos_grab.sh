#!/bin/sh
# Runs ON the Mac (macOS) via: ssh you@<mac> sh -s < tools/firmware/macos_grab.sh > dl/macos26/grab.tgz
# One-pass reference grab for Wi-Fi (DriverKit resources) and the GPU (AGX bundles, kernelcache,
# firmware, cache segments). Read-only on the Mac apart from /tmp.
G=/tmp/m5grab; rm -rf $G; mkdir -p $G/cache
DK=/System/DriverKit
(cd $DK && find . -path ./System/Library/dyld -prune -o -type f -print | tar cf - -T - 2>/dev/null) > $G/driverkit.tar
PB=$(ls -d /System/Volumes/Preboot/*/boot/*/ 2>/dev/null | head -1)
cp ${PB}System/Library/Caches/com.apple.kernelcaches/kernelcache $G/ 2>/dev/null
(cd ${PB}usr/standalone && tar cf $G/standalone.tar firmware 2>/dev/null)
for d in /System/Library/Extensions /System/Cryptexes/OS/System/Library/Extensions; do
  ls -d $d/AGX* $d/IOGPU* $d/AppleGPU* 2>/dev/null
done > $G/gpu-bundles.txt
tar cf $G/gpu-bundles.tar $(cat $G/gpu-bundles.txt) 2>/dev/null
ioreg -l -w0 > $G/ioreg-full.txt 2>&1
ioreg -l -w0 -p IODeviceTree > $G/ioreg-dt.txt 2>&1
system_profiler SPDisplaysDataType SPHardwareDataType > $G/sysprof.txt 2>&1
sw_vers > $G/swvers.txt
dd if=/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld/dyld_shared_cache_arm64e.01 of=$G/cache/Metal___TEXT_18cb4d000.bin bs=4096 skip=51909 count=730 2>/dev/null; echo 0 > $G/cache/Metal___TEXT_18cb4d000.skip
dd if=/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld/dyld_shared_cache_arm64e.02.dylddata of=$G/cache/Metal___DATA_CONST_1e5e24098.bin bs=4096 skip=2288 count=14 2>/dev/null; echo 152 > $G/cache/Metal___DATA_CONST_1e5e24098.skip
dd if=/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld/dyld_shared_cache_arm64e.02.dylddata of=$G/cache/Metal___AUTH_CONST_1ee465908.bin bs=4096 skip=28465 count=100 2>/dev/null; echo 2312 > $G/cache/Metal___AUTH_CONST_1ee465908.skip
dd if=/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld/dyld_shared_cache_arm64e.01 of=$G/cache/IOGPU___TEXT_1a55c2000.bin bs=4096 skip=152890 count=82 2>/dev/null; echo 0 > $G/cache/IOGPU___TEXT_1a55c2000.skip
dd if=/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld/dyld_shared_cache_arm64e.02.dylddata of=$G/cache/IOGPU___DATA_CONST_1e6743b08.bin bs=4096 skip=4623 count=5 2>/dev/null; echo 2824 > $G/cache/IOGPU___DATA_CONST_1e6743b08.skip
dd if=/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld/dyld_shared_cache_arm64e.02.dylddata of=$G/cache/IOGPU___AUTH_CONST_1f07f0028.bin bs=4096 skip=37564 count=11 2>/dev/null; echo 40 > $G/cache/IOGPU___AUTH_CONST_1f07f0028.skip
dd if=/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld/dyld_shared_cache_arm64e.01 of=$G/cache/AGXCompilerCore___TEXT_1ac747000.bin bs=4096 skip=181951 count=644 2>/dev/null; echo 0 > $G/cache/AGXCompilerCore___TEXT_1ac747000.skip
dd if=/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld/dyld_shared_cache_arm64e.02.dylddata of=$G/cache/AGXCompilerCore___DATA_CONST_1e683f610.bin bs=4096 skip=4875 count=9 2>/dev/null; echo 1552 > $G/cache/AGXCompilerCore___DATA_CONST_1e683f610.skip
dd if=/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld/dyld_shared_cache_arm64e.02.dylddata of=$G/cache/AGXCompilerCore___AUTH_CONST_1f0e89238.bin bs=4096 skip=39253 count=116 2>/dev/null; echo 568 > $G/cache/AGXCompilerCore___AUTH_CONST_1f0e89238.skip
dd if=/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld/dyld_shared_cache_arm64e.01 of=$G/cache/libGPUSupportMercury.dylib___TEXT_1bc577000.bin bs=4096 skip=247023 count=12 2>/dev/null; echo 0 > $G/cache/libGPUSupportMercury.dylib___TEXT_1bc577000.skip
dd if=/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld/dyld_shared_cache_arm64e.02.dylddata of=$G/cache/libGPUSupportMercury.dylib___DATA_CONST_1e6ecf1d0.bin bs=4096 skip=6555 count=1 2>/dev/null; echo 464 > $G/cache/libGPUSupportMercury.dylib___DATA_CONST_1e6ecf1d0.skip
dd if=/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld/dyld_shared_cache_arm64e.02.dylddata of=$G/cache/libGPUSupportMercury.dylib___AUTH_CONST_1f2756e50.bin bs=4096 skip=45602 count=2 2>/dev/null; echo 3664 > $G/cache/libGPUSupportMercury.dylib___AUTH_CONST_1f2756e50.skip
dd if=/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld/dyld_shared_cache_arm64e.05 of=$G/cache/libmetallinker.dylib___TEXT_22469d000.bin bs=4096 skip=7621 count=23 2>/dev/null; echo 0 > $G/cache/libmetallinker.dylib___TEXT_22469d000.skip
dd if=/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld/dyld_shared_cache_arm64e.06.dylddata of=$G/cache/libmetallinker.dylib___DATA_CONST_28f31d3f0.bin bs=4096 skip=269 count=2 2>/dev/null; echo 1008 > $G/cache/libmetallinker.dylib___DATA_CONST_28f31d3f0.skip
dd if=/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld/dyld_shared_cache_arm64e.06.dylddata of=$G/cache/libmetallinker.dylib___AUTH_CONST_299f41cc8.bin bs=4096 skip=36145 count=1 2>/dev/null; echo 3272 > $G/cache/libmetallinker.dylib___AUTH_CONST_299f41cc8.skip
cd /tmp && tar czf - m5grab && rm -rf $G
