# Firmware

The M5's coprocessors need Apple firmware that cannot be redistributed, so
it comes from the Mac's own macOS stub, whose version is a supported one
([docs/install.md](../../docs/install.md#supported-macos-versions)), not
from the main macOS. Some of it is personalized (signed for,
or calibrated to, the one Mac). The drivers load these files from
`/boot/firmware/apple/`:

| File | Used by | Made from (in macOS) |
|---|---|---|
| `j815-ftab.bin` | `apple_n1` (Wi-Fi, Bluetooth) | Preboot's `Centauri/ftab.bin` and its manifest, plus the `BWC3-*` radio calibration from the factory data, assembled the way `centaurid` does |
| `tpmtfw-j815.bin` | `apple_mtp` (trackpad) | the personalized Multitouch firmware in Preboot (`FUD`), re-serialized the way asahi-installer does |
| `isp_2226_02XX.dat`, `isp_2224_01XX.dat` | `apple_isp` (camera) | the sensor tunings embedded in `appleh16camerad` |

GPU, display, SSD, audio and the SMC need nothing here: iBoot loads their
firmware before m1n1 runs.

1. In macOS, `tools/fetch-firmware-macos-metal.sh` (`--firmware`) copies
   the sources from the stub, read-only, to the transfer partition's
   `firmware/`.
2. In FreeBSD, `eclipse-firmware` (`system/`) converts them with
   `eclipsefw` (`tools/installer/eclipsefw.c`) into `/boot/firmware/apple/`.
   The installer runs it; run it again as root after copying firmware from
   a stub with another supported version, then restart. Updates of the
   main macOS don't change it. Without a trackpad file from macOS it downloads the firmware
   from Apple's restore image (`eclipsefw ipsw`), at the first boot online.

The scripts here (`stub_fw_grab.sh`, `stub_kc_grab.sh`, `img4_payload.py`) collect material for driver work and the hypervisor
(`tools/hv/hvmacos.sh`); installing needs none of them.
