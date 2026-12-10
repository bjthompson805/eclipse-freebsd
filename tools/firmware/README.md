# Firmware

The M5's coprocessors need Apple firmware that cannot be redistributed. It
comes from your own Mac: from macOS, its Recovery, or Apple's restore image
(IPSW) for your model. Some of it is personalized (signed for, or
calibrated to, the one Mac), so even another J815's files are not a
substitute. The drivers load these files from `/boot/firmware/apple/`:

| File | Used by | What it is |
|---|---|---|
| `j815-ftab.bin` | `apple_n1` (Wi-Fi and Bluetooth) | The N1 chip's boot image, assembled the way macOS's `centaurid` does |
| `tpmtfw-j815.bin` | `apple_mtp` (trackpad) | The multitouch firmware, converted from macOS's format |
| `isp_2226_02XX.dat` | `apple_isp` (camera) | The camera sensor's tuning ("setfile") for the J815 module |
| `isp_2224_01XX.dat` | `apple_isp` | The setfile for the other sensor revision |

Put them in `dl/firmware/apple/` in this repository (git ignores `dl/`):
`tools/hv/mk-zfs-install-mfs.sh` copies them into the installed system. On a
running system, copy them to `/boot/firmware/apple/` and reboot.

GPU, display (DCP), SSD (ANS), audio (AOP) and the SMC need nothing here:
their firmware is loaded by iBoot before m1n1 runs.

## Wi-Fi and Bluetooth: `j815-ftab.bin`

`n1_image.py` builds it from three of your Mac's files, all read in macOS:

1. **The firmware table**, `ftab.bin`, in the Preboot volume:
   `/System/Volumes/Preboot/<uuid>/boot/<hash>/usr/standalone/firmware/Centauri/`.
2. **Its IMG4 manifest** (`.im4m`) from the same directory. The manifest is
   signed for this chip family and board, not for one unit's nonce, so it
   can be reused across boots.
3. **The radio calibration**, `BWC3-<chip>-<ECID>`, from the factory data
   (a `com.apple.factorydata` directory; `sudo find / -name 'BWC3-*'` in
   macOS finds it). This one is unique to your Mac.

```sh
python3 tools/firmware/n1_image.py ftab.bin centauri.im4m BWC3-... dl/firmware/apple/j815-ftab.bin
```

The result has the manifest stitched in after the entry table (macOS's
`setManifestToTopOnData`), plus the `nvrm` (NVRAM overrides), `_cal`
(calibration), `_apb` and `_bpb` (Wi-Fi and Bluetooth patch bay) entries
`centaurid` adds. For the reference Mac it is 34,134,834 bytes, the size
`centaurid` sent. The patch-bay values in `n1_image.py` are J815's (from its
`centauri` registry node); another board needs its own.

`ftab_stitch.py` (manifest only) and `ftab_ticket.py` (manifest appended)
are earlier steps of the same work, kept for comparison.

## Trackpad: `tpmtfw-j815.bin`

From the restore image for your model. `ipsw_fetch.py` reads single members
of a remote IPSW with HTTP range requests, so the multi-gigabyte image is
never downloaded:

```sh
python3 tools/firmware/ipsw_fetch.py <IPSW URL for Mac17,4> list Multitouch
python3 tools/firmware/ipsw_fetch.py <IPSW URL> get Firmware/J815_Multitouch.im4p dl/J815_Multitouch.im4p
python3 tools/firmware/mtfw_convert.py dl/J815_Multitouch.im4p dl/firmware/apple/tpmtfw-j815.bin
```

The reference file came from `UniversalMac_26.6.2_25G83_Restore.ipsw`.
`mtfw_convert.py` follows the serializer in asahi-installer
(`asahi_firmware/multitouch.py`).

## Camera: `isp_*.dat`

The setfiles are embedded in `appleh16camerad`, which the main macOS keeps
in a sealed volume but the Recovery container has in its base system image
(`arm64eBaseSystem.dmg`). FreeBSD can read that container with the
`apfs-fuse` in `tools/apfs-fuse` (FreeBSD device support added; the main
macOS containers fail to open because their keys are not available), then
mount the DMG and carve the files out of the binary. In macOS 27.2.1
(26B131) they sit at:

| Setfile | Offset in `appleh16camerad` | Size |
|---|---|---|
| 2226_02 (J815) | `0x3c6000` | `0x6ff4` |
| 2226_01 (not used on J815) | `0x3cd000` | |
| 2224_01 | `0x3d5000` | `0x6ff4` |

Other macOS releases move them; each starts with its sensor ID word (for
example `0x22260201`). Without a setfile the camera works but its picture is
dark and tinted.

## For the hypervisor

`stub_fw_grab.sh` and `stub_kc_grab.sh` copy the stub macOS's kernelcache and
its boot firmware (SPTM, TXM, exclaves, trust caches), which
`tools/hv/hvmacos.sh` needs to run macOS 27 under m1n1's hypervisor for
tracing. `img4_payload.py` unwraps IMG4 payloads. `macos_grab.sh` and
`macos_grab_bt.sh` collect reference material from macOS (driver bundles,
registry dumps, Bluetooth logs) for driver work. None of these are needed to
install.
