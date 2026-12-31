# Hardware

The M5 MacBook Air (Mac17,4, J815, SoC T8142) and what drives each part.
The kernel drivers are in `freebsd/src/sys/arm64/apple/`; the display and
GPU drivers are in `freebsd/drm-kmod/`. Many are ports of Aurora Silicon's
and Asahi Linux's Linux drivers, checked against traces of macOS running
under m1n1's hypervisor.

| Part | Driver | Status |
|---|---|---|
| Interrupts | `apple_aic` (AIC v3) | Works, with the fast IPIs and timer FIQs |
| CPUs (6 E + 4 P) | `apple_aic`, m1n1's reservations, `hw.apple_aic.xnu_pm=2` | All 10 run |
| CPU frequency | `apple_cpufreq`, `powerd` | Per cluster (E 300–2964 MHz, P up to 4464 MHz); `powerd` runs one policy per cluster |
| Power domains | `apple_pmgr`, `apple_pmc` | Works |
| Pins, GPIO interrupts | `apple_pinctrl` | Works |
| IOMMUs | DART support in the drivers, `apple_dart` (N1 errors) | Works; DARTs that cannot bypass get 16 KiB-granule domains |
| Coprocessor mailboxes | `apple_rtkit` | Works (ANS, DCP, GPU, AOP, ISP, N1) |
| Internal SSD | `apple_ans` (ANS2 NVMe) | Works; reads about 3.5 GB/s; ZFS root |
| Display | `appledrm` (DCP) | Built-in panel, with backlight; `drm_panic` draws panics over the desktop |
| GPU | `apple_agx` (firmware interface), `agxdrm` (drm/asahi UAPI) | Vulkan (Honeykrisp) and OpenGL (asahi) |
| Keyboard | `apple_mtp` | Works, with the caps lock LED; also in U-Boot and at the loader prompt |
| Trackpad | `apple_mtp`, `hmt` | Multitouch through libinput; haptic click |
| Keyboard backlight | `apple_fpwm`, `pwm_leds` | Works, through `backlight(8)` |
| Wi-Fi | `apple_n1` (N1 "Centauri") | WPA2-PSK, scans and joins, as `n1w0` |
| Bluetooth | `apple_n1` | Classic and LE, through netgraph; headset pairing, encryption, reconnect |
| Headphone jack | `apple_aop`, `apple_admac`, `apple_macaudio`, `cs42l84` | Playback with jack detection, as `/dev/dsp0` |
| Speakers | `apple_macaudio`, `tas2764`, `speakersafetyd` | Six amplifiers with speaker protection (the speakers stay muted until `speakersafetyd` runs) |
| Camera | `apple_isp` | V4L2 `/dev/video0`, NV12 at up to 1280×720, tuned with the sensor's setfile |
| Video decoder | `apple_avd` | HEVC, H.264 (not interlaced), VP9 and AV1 (without film grain), 4:2:0 with 8 and 10 bits, tried up to 4K, with the open firmware (`video/avd-fw`), as a V4L2 stateless decoder. VA-API programs use it through Aurora's `libva-v4l2_request` (the package of that name). With `avddmabuf` loaded, the GPU takes the pictures where they are, without a copy. The decoder is off when nothing uses it. Loaded at boot by `eclipse-system` (`/usr/local/etc/rc.conf.d/kld`; `eclipse_video_enable="NO"` in `rc.conf` leaves it out) |
| I2C | `apple_i2c` | Works (audio codecs) |
| Battery, AC | `apple_smc`, `apple_smc_battery` | Charge, cycles, voltage, AC line; charge limit |
| Temperatures | `apple_smc_temp` | Board temperatures and the firmware's thermal pressure level |
| Clock | `apple_pmu_rtc` | Reads the time (read-only) |
| Watchdog | `apple_wdog` | Works; takes over from U-Boot |
| Reboot, power-off | `apple_smc_reboot` | Both work |
| USB | `dwc3`/xHCI behind the USB DART | The left front port (USB0) as host. The left rear port (USB1) carried m1n1's proxy through the bring-up and FreeBSD leaves it alone |
| Ambient light sensor | | **Not working** |

## Not covered yet

| | |
|---|---|
| Suspend and resume | Not implemented |
| External displays | The display driver's external-display support is stubbed |
| Microphones | The headset microphone path exists in `cs42l84`; recording was not verified |
| Touch ID | Not supported (`apple_sep`, the Secure Enclave's driver, only reads and has no Touch ID part) |

## Notes per part

- **SMP** needed three things: m1n1 marking the CTRR and SEP ranges
  `no-map`, the CPU power-gate setup macOS does at boot
  (`hw.apple_aic.xnu_pm=2`), and an entropy seed early in boot (an unseeded
  `random(4)` stalled the secondaries).
- **The SSD** works only after m1n1 primes the ANS coprocessor on a cold
  boot (see [boot.md](boot.md)).
- **Wi-Fi** needs the per-Mac boot image described in
  [tools/firmware/README.md](../tools/firmware/README.md). The network is
  set with the `hw.apple_n1.ssid` and `hw.apple_n1.pmk` loader tunables;
  `n1wifi` (in `src/`) scans, lists, joins and prints the key for another
  network at run time. The interface is documented in
  [subsystems/n1-wifi-interface.md](subsystems/n1-wifi-interface.md). The
  driver joins only a network seen in its scan at boot; if it is out of
  range, DHCP gives up after about 15 seconds.
- **Bluetooth** uses the vendor command sequences macOS sends (captured from
  macOS's own HCI traffic): the stock scan and connect commands are refused.
- **Speakers**: the kernel side mirrors the ALSA controls
  `speakersafetyd` uses, so its FreeBSD port only swaps the device layer;
  [subsystems/speaker-interface.md](subsystems/speaker-interface.md)
  is that contract.
- **The GPU** passes, with no failures, these Vulkan CTS groups on the
  reference Mac: clipping, fragment operations, dynamic state, conditional
  rendering, depth, rasterization, draw, multiview, GLSL, mesh shaders, UBO,
  SSBO and texture. The open items are in [future.md](future.md).
- **The display** uses the whole panel including the strip beside the camera
  notch when `compat.linuxkpi.appledrm_show_notch=1`; the desktop keeps that
  strip empty. Panics are drawn below the notch.
