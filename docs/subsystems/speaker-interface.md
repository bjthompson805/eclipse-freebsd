# M5 speaker interface (FreeBSD, J815)

Kernel side: `sys/arm64/apple/apple_macaudio_spk.c` (module `apple_macaudio`)
and `tas2764.c` (module `tas2764`) in `freebsd/src`. It ports the speaker
half of aurora-silicon's `sound/soc/apple/macaudio.c` (pinned in
`research/ref-aurora/aurora-audio`): the speaker link, the sense capture and the speaker
protection interlock ("Speaker Volume Unlock" and the "Speaker Protection"
lease). This document is the contract for a FreeBSD port of
speakersafetyd: every ALSA control and PCM it uses has an equivalent below.

Unit numbers below are those of a J815 with the jack at pcm0. Look them up
rather than hard-coding: the speaker device is the pcm whose
`dev.pcm.N.speaker` node exists; the sense device is the pcm with
description "Apple M5 audio (speaker sense)" (`dev.pcm.N.%desc`).

## 1. Devices

| Device | What | ALSA equivalent |
|---|---|---|
| `/dev/dsp1` (pcm1) | Speaker playback. 48000 Hz, S32_LE, 2 channels (vchans on, so any format sound(4) converts). | the card's speaker PCM (Secondary FE) |
| `/dev/dsp2` (pcm2) | Speaker sense capture, capture only, **bit-perfect**: 48000 Hz, presented as 6 x S32_LE (the frame of **12 S16 words**, 2 per amp; see 1.2), no format conversion, no vchans. | `hw:<card>,2` (`visense_pcm = 2`) |
| `/dev/spkctl1` | Owner device (root, 0600). Holding it open = holding `SNDRV_CTL_IOCTL_ELEM_LOCK` on every speaker control. Exclusive. | `snd_ctl_elem_lock()` on each control |
| `/dev/dsp0` (pcm0) | Headphone jack, unchanged, stays the default unit. | |

### 1.1 Speaker playback (pcm1)

- Stereo in; the driver fans it out to the six amps the way macaudio's
  TDM masks place them: left -> even slots, right -> odd slots. Slot k is
  amp k of the Speaker dai-link (ADT speaker-config order):

  | slot | amp (sound-name-prefix) | I2C | channel |
  |---|---|---|---|
  | 0 | Left Woofer 1 | 0x38 | L |
  | 1 | Right Woofer 1 | 0x3b | R |
  | 2 | Left Tweeter | 0x39 | L |
  | 3 | Right Tweeter | 0x3c | R |
  | 4 | Left Woofer 2 | 0x3a | L |
  | 5 | Right Woofer 2 | 0x3d | R |

  There is no 6-channel (per-amp) input yet: sound(4)'s six-channel
  format is 5.1, which would need a feeder matrix that does not match the
  amps. (A later raw per-amp mode would be a second, bit-perfect device.)
- Samples are S32 truncated to 24 bits (the AOP stream is S24_LE in 32-bit
  words), as on the jack.
- The stream always runs when opened and started, whatever the interlock
  says. While the interlock does not let the speakers sound, the driver
  sends silence and keeps the amps in shutdown. **No open/start error is
  returned for a refused start** (macaudio returns -EPERM from the trigger;
  sound(4) would mark the channel dead). Refusals under the lease are
  counted in `speaker.refused`.

### 1.2 Sense capture (pcm2)

- Open read-only, then set exactly: `SNDCTL_DSP_SETFMT AFMT_S32_LE`,
  `SNDCTL_DSP_CHANNELS 6`, `SNDCTL_DSP_SPEED 48000`. sound(4) carries at most
  8 channels (feeder_matrix refuses 12 even bit-perfect), so the 12 S16 words
  of a frame are presented as 6 S32 "channels": the same 24 bytes, which the
  reader takes back in place as 12 x int16. Bit-perfect means the channel
  reports the hardware format whatever is asked: check the values the ioctls
  return.
- Frame = 12 x int16 = 24 bytes. Word 2k / 2k+1 are what the amp k's
  `ti,vmon-slot-no` / `ti,imon-slot-no` place there; j815.conf's
  `vs_chan` / `is_chan` already describe the layout (pair k = speaker k,
  voltage first). Same data as Linux's sense PCM.
- Data flows only while the speaker stream runs (the sense words are the
  speaker serializer's RX). While nothing plays, `read()` blocks; after
  `hw.snd.timeout` seconds (default 5) without data it returns **EAGAIN**
  (EWOULDBLOCK): retry. Linux sets the sense stream's wait_time to
  infinity; there is no per-channel equivalent here. A non-blocking fd
  returns EAGAIN at once.
- Realign (aurora's `realign_sense`): each time the speaker stream starts,
  a running sense capture's DMA is restarted at a frame boundary before
  the speaker serializer starts. The PCM side carries on; at most the
  period in progress is lost (a gap, never a shifted frame).
- The V/I samples are real only when the amps are up and the per-amp
  `vsense` / `isense` switches are on; otherwise zeros.

## 2. Controls (sysctl)

All under `dev.pcm.1.speaker` (the speaker device). Every node is readable
by anyone. Writes need root (sysctl), and **when an owner exists, only the
owner process** (the pid that opened `/dev/spkctl1`) may write the
controls marked "owner" (EPERM otherwise) -- the equivalent of ALSA's
element lock.

### 2.1 Per amp: `dev.pcm.1.speaker.<amp>.*`

`<amp>` is the sound-name-prefix lower-cased with non-alphanumerics as `_`:
`left_woofer_1`, `right_woofer_1`, `left_tweeter`, `right_tweeter`,
`left_woofer_2`, `right_woofer_2`. The original prefix is in `.name`.

| sysctl | type | RW | ALSA control | semantics |
|---|---|---|---|---|
| `name` | string | R | prefix | "Left Woofer 1" |
| `index` | int | R | | codec order = TDM slot |
| `volume` | int | RW owner | `<prefix> Speaker Volume` | integer value; 0 = mute; dB = `volume_db_min + volume * volume_db_step` (mB). Write > `volume_max` -> EINVAL (ASoC rejects values above platform_max). EPERM while leased. |
| `volume_min` | int | R | | 0 |
| `volume_max` | int | R | (TLV max after `snd_soc_limit_volume`) | **dynamic**: 1 while locked, 161 (-20 dB, the driver cap) while unlocked or leased. Re-read before each conversion. |
| `volume_db_min` | int | R | TLV min | -10050 mB (value 0; value 0 is mute, TLV "mute" flag) |
| `volume_db_step` | int | R | TLV step | 50 mB |
| `amp_gain` | int | RW owner | `<prefix> Amp Gain Volume` | level; dB = `amp_gain_db_min + amp_gain * amp_gain_db_step`. > `amp_gain_max` -> EINVAL. EPERM while leased (fixed at max). |
| `amp_gain_min` / `amp_gain_max` | int | R | TLV range | 0 / 0 here (tas2764 pins the lowest level, below the ADT's 15) |
| `amp_gain_db_min` / `amp_gain_db_step` | int | R | TLV | 1100 / 50 mB |
| `vsense` | int 0/1 | RW owner | `<prefix> VSENSE Switch` | voltage sense ADC power. Write other than 0/1 -> EINVAL. |
| `isense` | int 0/1 | RW owner | `<prefix> ISENSE Switch` | current sense ADC power |

Converting like alsa-lib (`snd_ctl_convert_from_db(..., Round::Floor)`):
`v = floor((mB - db_min) / db_step)`, clamped to `[min, max]`. To dB:
`mB = db_min + v * db_step`, and v = 0 of `volume` is mute
(`get_db_range` then reports the mute value as its minimum).

### 2.2 Card: `dev.pcm.1.speaker.*`

| sysctl | type | RW | ALSA control | semantics |
|---|---|---|---|---|
| `sample_rate` | int | R | `Speaker Sample Rate` | 48000 from the first start of the speaker stream until its channel is freed (with vchans: until the device detaches); 0 before. |
| `unlock` | int | RW owner | `Speaker Volume Unlock` | read: 1 unlocked, 0 locked. Write the magic to ping (see 3). Writing 0 or 1 is a no-op for anyone (a saved state written back). |
| `unlock_magic` | int | R | `UNLOCK_MAGIC` | -557728235 = (int32)0xdec1be15 |
| `unlock_timeout_ms` | int | R | `SPEAKER_LOCK_TIMEOUT` | 250 |
| `interface` | int | RW root | `Speaker Protection Interface` | 0 "Speaker Volume Unlock" (default at every attach), 1 "Speaker Protection" (lease) |
| `lease` | int | RW owner | `Speaker Protection` | read 1 while a grant runs; write ms (10..100) to grant/renew, 0 to release |
| `lease_min_ms` / `lease_max_ms` / `lease_unowned_ms` | int | R | | 10 / 100 / 30000 |
| `owner_pid` | int | R | | pid holding `/dev/spkctl1`, 0 if none |
| `playing` | int | R | (`bes_active`) | the speaker stream is started; the unlock lease counts down only then |
| `amps_on` | int | R | | amps out of shutdown |
| `failed` | int | R | `speaker_lock_failed` / `spk_floor_failed` | bit 0: a volume lock did not take; bit 1: a floor did not take. Either refuses speaker sound until the module is reloaded. |
| `refused` | uint | R | debugfs `speaker_starts_refused` | starts without a grant under the lease |
| `amps` | int | R | | 6 |

Per-amp diagnostics of the amp driver itself stay at `dev.tas2764.N.*`
(volume, amp_gain, powered, fault_bits, fault_events, temperature).

## 3. "Speaker Volume Unlock" protocol (what speakersafetyd uses)

Ported from macaudio's `macaudio_vlimit_*` / `macaudio_slk_*`.

1. Open `/dev/spkctl1` read-only or read-write and keep it open for the
   daemon's life. EBUSY if someone else holds it. This takes the element
   lock on every speaker control at once (macaudio checks that every
   volume control is locked by the unlock control's owner; one owner
   device makes that true by construction). Opening resets the unlock
   lease: a new owner always starts locked.
2. Set up the controls exactly as `Mixer::new()` does: `vsense=1`,
   `isense=1` per amp (read back: 1), read `amp_gain_max` and write it to
   `amp_gain`.
3. Ping: write `unlock_magic` to `unlock`. Results:
   - 0: the unlock lease is now 250 ms of *playing* time. The lease does
     not count down while the speaker stream is stopped (`playing` = 0), so
     a ping before playback keeps the speakers unlocked until 250 ms of
     playback pass without another ping.
   - EPERM: not the owner (or no owner).
   - EBUSY: the lease interface is in charge (`interface` = 1).
   - ETIMEDOUT: the lock was lost since the last successful ping (the
     lease ran out, the interface switched, the module locked the
     volumes). Reported once; nothing is unlocked. speakersafetyd treats
     this as fatal and restarts (cold path), as on Linux.
   - 0 during system suspend: ignored.
4. Unlocked (`unlock` reads 1): `volume_max` becomes 161; volumes may be
   written up to it. The daemon's own ceilings (j815.conf `max_volume_db`
   -24 dB woofers, -32 dB tweeters) are below it. Locked: `volume_max` is
   1 and every volume above 1 is clipped to 1 (not restored on the next
   unlock: the daemon rewrites them, as on Linux; only a system sleep
   saves and restores them).
5. Ping at least every 250 ms while playing (speakersafetyd pings once per
   sense period, 4096 frames = 85 ms).
6. Close (or die): the lock is released at once; volumes locked (<= 1),
   speaker data replaced by silence, amps shut down.

State the kernel keeps while locked, on top of macaudio: silence instead
of the -100 dB floor, and the amps in shutdown. While unlocked, speaker
data passes and the amps run at the written volume, never above -20 dB.

## 4. "Speaker Protection" lease (optional engine interface)

Ported from `macaudio_spk_*`. Not used by speakersafetyd; for an engine
that sits in the signal path (speakerguardd v2 style).

- `interface` = 1 (root): enter the lease. The volume lock is locked
  first, the speakers go silent, every volume goes to 0 (mute, the
  lease's safe level), the amp gains are fixed at `amp_gain_max`, then
  the lock's ceiling is lifted (volumes stay 0). Without an owner for
  30 s the interface falls back to 0 (locked). EBUSY during suspend, EIO
  after a failed lock/floor.
- Grant: the owner writes `lease` = ms (10..100). The volumes go to the
  operating gain (macaudio: 0 dB; here capped at -20 dB), speaker data
  passes and the amps come up while the speaker stream runs. Renew by
  writing again before it runs out. The gate is checked against the
  lease's end on every period, and a timer closes it at the end; the
  stream is then silenced at once and the floor (volumes 0, amps down)
  follows from a worker. The owner's next write returns ETIMEDOUT once.
- Release: write 0, close the owner device, or a new owner opening it:
  the amps ramp down (macaudio's steps -26, -32, -40, -50 dB below the
  -20 dB operating gain, 0.5 ms apart, at most 10 ms and never past the
  lease's end) while the data still flows, then silence and the floor.
- Writes: EINVAL out of range; EPERM not the owner; EBUSY not leased or
  suspending; ETIMEDOUT lapsed; EIO floor failed.
- `volume` / `amp_gain` writes return EPERM while leased (the driver's).
- Not ported: "Speaker Protection Crossover" and the tweeter high-pass
  restore (J815's config has no `tweeter_hpf_granted`: the tweeters keep
  the 800 Hz high-pass always), the software-gain amp paths (MAX98360A),
  `spk_fixed_ceiling`.

## 5. System sleep

As `macaudio_pm_notify()`, on `power_suspend_early` / `power_resume`: the
gate closes and the lease floors before anything waits; the unlock lease
ends (volumes saved and locked); after resume the owner's first lease
write returns ETIMEDOUT and the volumes stay locked until the next ping,
which restores the saved volumes. (Suspend does not exist on the M5 port
yet.)

## 6. Safety invariants and where they live

| Invariant | Where |
|---|---|
| Digital volume never above -20 dB, amp gain never above level 0 | `tas2764_write_dvc()`, `tas2764_write_gain()` (clamp on every write, read back before the amp leaves shutdown) |
| Locked: volume <= 1, silence, amps down | `mas_vlimit_unlock()`, `mas_sound_ok()`, `mas_amps_sync()` |
| Amps up only while the speaker stream runs and the interlock allows sound | `mas_amps_sync()` |
| No speakers unless the machine is J815/J813 and every amp has its ADT level | `mas_setup_amps()` (macaudio's admission) |
| Lease end enforced per period, independent of the timer | `mas_spk_admitted()` in `mas_play_fill()` |
| Failed lock or floor refuses speakers until reload | `lock_failed` / `floor_failed` |
| Tweeters always behind the 800 Hz high-pass | `tas2764_program()` |
| Fault latch drops the shared shutdown line for good | `tas2764_poll()` |

## 7. ALSA call map for the speakersafetyd port

| speakersafetyd (alsa-rs) | FreeBSD |
|---|---|
| `Ctl::new("hw:<card>")` | `open("/dev/spkctl1", O_RDONLY)` (keep it), then `sysctlbyname()` on the nodes |
| `elem_lock(id)` (every Elem) | implied by the open; nothing per control |
| `elem_read` / `elem_write` of `<prefix> VSENSE Switch` / `ISENSE Switch` | `dev.pcm.1.speaker.<amp>.vsense` / `.isense` |
| `<prefix> Amp Gain Volume`, `get_db_range` + `convert_from_db(max, Floor)` | `.amp_gain`, range from `.amp_gain_min/max`, dB from `.amp_gain_db_min/step` |
| `<prefix> Speaker Volume`, `convert_from_db(lvl, Floor)`, write, read back | `.volume`, with `.volume_max` (re-read: it changes with the lock) and `.volume_db_min/step`; read back equals the write when within range |
| `int_to_db` | `db_min + v * db_step` (v = 0 of volume: mute) |
| `Speaker Sample Rate` | `dev.pcm.1.speaker.sample_rate` |
| `Speaker Volume Unlock` write `UNLOCK_MAGIC` | write `unlock_magic` to `dev.pcm.1.speaker.unlock`; errno as in 3 |
| `PCM::new("hw:<card>,2", Capture)`, S16, 12 ch, rate | `open("/dev/dsp2", O_RDONLY)`, SETFMT/CHANNELS/SPEED as in 1.2 |
| `io_i16().readi(buf)` (blocks) | `read()` of `period * 24` bytes; loop on short reads; EAGAIN after `hw.snd.timeout` idle seconds: retry |
| ESTRPIPE (suspend) | none (no suspend yet); a reopen works the same |
| card name from `hw:<card>` / machine name | `dev.pcm.1.speaker.amps`, `hw.fdt.compatible` / `/sound` `model` |
