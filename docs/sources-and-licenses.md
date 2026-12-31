# Sources and licenses

Eclipse FreeBSD holds its sources directly: nothing is fetched from another
repository at build time. Each imported tree was copied, without its
history, from the branch it was developed on; that branch started from the
upstream commit named here. The development history of those branches
stays in their own repositories and is not needed to build anything here.

| Directory | Imported from | Based on | License |
|---|---|---|---|
| `freebsd/src` | bjthompson805/freebsd-src, branch `darwin`, `328430c0d`; updated here since | FreeBSD `release/15.2.0` (`188a898239`) | FreeBSD's (BSD-2-Clause and others; `COPYRIGHT`). `sys/compat/mach` is NextBSD's Mach (OSF/CMU Mach licenses, per file); the M5 drivers and `sys/compat/darwin` are BSD-2-Clause |
| `freebsd/drm-kmod` | bjthompson805/drm-kmod, branch `m5`, `e2ff909c82` | FreeBSD drm-kmod `6.12-lts` | Per file: MIT and GPL-2.0 (Linux DRM); `apple/` (from Linux's DCP driver) GPL-2.0-only OR MIT; `agx/` BSD-2-Clause |
| `graphics/mesa` | bjthompson805/mesa-aurora, branch `m5-metal`, `8c0df65a536`; updated here since | aurora-silicon/mesa at `aurora-27.0.0-beta3` (`ede6b1ff5d1`) | MIT and others (`docs/license.rst`) |
| `darwin/darling` | bjthompson805/darling, branch `m5-freebsd`, `5b92586a` | darlinghq/darling `master` | GPL-3.0 (`LICENSE`); the Apple sources under `src/external` keep their own licenses (APSL-2.0 and others) |
| `boot/m1n1` | bjthompson805/m1n1, branch `m5`, `def06615` | AsahiLinux/m1n1 `main` | GPL-2.0 from m1n1 2.0, MIT for earlier code (`LICENSE`, `LICENSE.MIT`) |
| `boot/m1n1/artwork` | AsahiLinux/artwork `80d14f8b` | | its own (`artwork/README.md`) |
| `boot/u-boot` | bjthompson805/u-boot, branch `m5`, `d6ea5336` | AsahiLinux/u-boot `asahi` | GPL-2.0+ (`Licenses/`) |
| `boot/dts` | aurora-silicon/linux, `t8142-j815.dts` after the C preprocessor | | GPL-2.0+ OR MIT (as Linux's Apple device trees) |
| `video/avd-fw` | aurora-silicon/avd-fw `main`, `f51f487e97bf` | AsahiLinux's avd-fw | MIT (`LICENSE`) |
| `freebsd/src/sys/arm64/apple/avd/avd-hevc.c`, `avd-inst.h` | aurora-silicon/linux `main`, `0021a24a6817` (`drivers/media/platform/apple/avd`) | AsahiLinux's AVD driver | GPL-2.0 (`avd-hevc.c`; so the `apple_avd` module is too), MIT (`avd-inst.h`) |
| `freebsd/src/sys/arm64/apple/avd/avd-h264.c`, `avd-h264-parse.c`, `avd-h264-parse.h`, `avd-h264-params.h` | aurora-silicon/linux `main`, `0021a24a6817` (`drivers/media/platform/apple/avd`) | AsahiLinux's AVD driver | GPL-2.0 |
| `freebsd/src/sys/arm64/apple/avd/v4l2-h264.c`, `v4l2-h264.h` | aurora-silicon/linux `main`, `0021a24a6817` (`drivers/media/v4l2-core`, `include/media`) | Linux | GPL-2.0 (`v4l2-h264.c`), GPL-2.0+ (`v4l2-h264.h`) |
| `freebsd/src/sys/arm64/apple/avd/avd-vp9.c`, `avd-av1.c`, `avd-av1-entropymode.c`, `avd-av1-entropymode.h` | aurora-silicon/linux `main`, `ca39577e6a92` (`drivers/media/platform/apple/avd`) | AsahiLinux's AVD driver | GPL-2.0; BSD-2-Clause with the Alliance for Open Media's patent license (`avd-av1-entropymode.c`) |
| `freebsd/src/sys/arm64/apple/avd/v4l2-vp9.c`, `v4l2-vp9.h` | aurora-silicon/linux `main`, `ca39577e6a92` (`drivers/media/v4l2-core`, `include/media`) | Linux | GPL-2.0 (`v4l2-vp9.c`), GPL-2.0+ (`v4l2-vp9.h`) |
| `audio/speakersafetyd` | bjthompson805/speakersafetyd, branch `freebsd`, `7b492f1` | aurora-silicon/speakersafetyd `main` | Its `LICENCE.MIT` and `LICENSE` (GPL-2.0) files |
| `freebsd/ports` | bjthompson805/freebsd-ports, branch `m5`, `c6e059551` | FreeBSD ports `main` | BSD-2-Clause (the ports framework); the patches follow each port's software. `multimedia/libva-v4l2_request` is our own: it builds aurora-silicon/libva-v4l2_request `d98f11e896ea` (GPL-3.0+), fetched from GitHub |

## What was left out of the imports

- **drm-kmod**: the `amd`, `radeon` and `i915` drivers (about 500 MB, nearly
  all register headers), which this Mac never builds. The top Makefile no
  longer lists them.
- **Darling**: ten submodules no component in use builds from and nothing
  links into: `perl`, `python_modules`, `swift-crypto`, `pyobjc`, `gnutar`,
  `glut`, `OpenCombine`, `swift-cmark`, `swift-foundation`, `libkqueue`.
  `openjdk` is present only as the headers the build uses. Darling's ICU
  data file, a Git LFS object missing from Darling's server, is replaced by
  ICU 78.1's official data (without Apple's additions). The `.gitmodules`
  files remain as a record of where each directory came from; nothing reads
  them.

## Fetched at build time

- FreeBSD's binary packages and the ports' distribution files (FreeBSD's
  own servers, and GitHub for `libva-v4l2_request`).
- The sources of the Mach-O host libraries
  (`darwin/darling/src/native/macho/build-native-libs.sh`, checked against
  the hashes FreeBSD's ports record for the same versions).
- Rust crates for m1n1 and speakersafetyd (crates.io), and the Rust
  toolchain (rustup).
- Apple's firmware and Metal compiler come from your own Mac
  ([tools/firmware/README.md](../tools/firmware/README.md)).

## Eclipse FreeBSD's own files

The scripts, documentation and tools outside the imported trees were
written for this system (some started in the private `m1n1-env` repository
the bring-up used). They are under the BSD 2-Clause license
([LICENSE](../LICENSE)), except `research/ref-aurora` (Aurora Silicon's
files, GPL-2.0 as their headers say).
