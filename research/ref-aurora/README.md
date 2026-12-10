# Aurora Silicon reference sources

Unmodified copies of the Linux driver files from
[aurora-silicon/linux](https://github.com/aurora-silicon/linux) that the M5
drivers in `freebsd/src/sys/arm64/apple` were ported from or checked
against, kept so each port can be compared with its original. They are
GPL-2.0 (or as each file's header says) and are not built.

| Directory | Contents | Commit |
|---|---|---|
| `aurora/` | DART and its page tables, RTKit, the mailbox, SART, PCIe (including `pcie-t8152.c`), SPMI, the PMU RTC, DWC3 and ATC, the DockChannel HID driver, the M5 power-policy and sleep headers, and the Centauri (N1) driver in two versions | `integration/aurora` at the time of each port (the GPU firmware comparison in `research/agx_fw_test` uses `b4cd7b3e15f4`) |
| `aurora-n1/` | The Centauri Wi-Fi control path the `apple_n1` Wi-Fi commands come from | `5746ef8a5afd` (see `SHA`) |
| `aurora-audio/` | macaudio, the codec and amplifier drivers, ADMAC, the I2C and pinctrl drivers, the audio device-tree bindings | `5746ef8a5afd` (see `SHA`) |
