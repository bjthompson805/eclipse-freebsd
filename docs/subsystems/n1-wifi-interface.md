# M5 Wi-Fi control interface (FreeBSD, J815 / N1)

Kernel side: `sys/arm64/apple/apple_n1.c` (built into the kernel) with the
ABI header `sys/arm64/apple/apple_n1_wifi.h` in `freebsd/src`. Test tool:
`src/n1wifi` (same header, copied as `n1wifi.h`). The firmware commands
are ported from aurora-silicon's `drivers/net/wireless/apple/centauri/
centauri_wifi.c` (pinned copy in `research/ref-aurora/aurora-n1`, with its commit in `SHA`).

The N1 firmware does 802.11, association and the WPA2 4-way handshake
itself. The host sees a plain Ethernet interface, **n1w0**; there is no
net80211, no `wlan0`, no wpa_supplicant and no `ifconfig scan`. Everything
Wi-Fi-specific goes through **/dev/n1wifi**.

## 1. Device and permissions

`/dev/n1wifi`, root:wheel, mode 0644. Open it `O_RDONLY`; every command is
an ioctl, and each command checks its caller itself:

| ioctl | who | blocking |
|---|---|---|
| `N1WIFI_STATUS` | anyone | no |
| `N1WIFI_LIST` | anyone | no |
| `N1WIFI_SCAN` | root, or a member of wheel (gid 0) or operator (gid 5) | no, starts a scan |
| `N1WIFI_JOIN` | root (PRIV_DRIVER) | no, starts a join |
| `N1WIFI_DISCONNECT` | root | yes, about 0.1 s |
| `N1WIFI_RADIO` | root | yes |

So the shell reads status and the network list and starts scans itself;
join/disconnect/radio go through `eclipse-priv`. devfs.rules can tighten
the mode further if wanted.

Busy rules: one scan or join at a time. `SCAN` and `JOIN` return `EBUSY`
while a scan or join runs; `DISCONNECT`/`RADIO` return `EBUSY` while a join
runs (as aurora's `wifi_disconnect`) and wait for a running scan. With the
radio off, `SCAN` and `JOIN` return `ENETDOWN`.

## 2. ioctls

Structures (all fixed size, no pointers; `#[repr(C)]` mirrors work as is):

```c
struct n1wifi_bss {             /* 52 bytes */
	uint8_t  bssid[6];
	uint8_t  ssid_len;          /* 0: hidden */
	uint8_t  channel;
	uint8_t  ssid[32];          /* raw bytes, not NUL terminated */
	int8_t   rssi;              /* dBm */
	uint8_t  band;              /* 0 2.4 GHz, 1 5 GHz */
	uint16_t security;          /* N1WIFI_SEC_* */
	uint16_t rsn_caps;
	uint16_t reserved;
	uint32_t scan_gen;          /* scan that last saw it */
};
struct n1wifi_list {            /* 3336 bytes */
	uint32_t count;
	uint32_t scan_gen;
	struct n1wifi_bss bss[64];
};
struct n1wifi_status {
	uint32_t version;           /* 1 */
	uint32_t flags;             /* N1WIFI_F_* */
	uint32_t scan_gen, join_gen;
	int32_t  join_error;        /* errno of the last join */
	uint16_t join_status;       /* firmware status of the last join */
	uint8_t  mac[6];
	uint8_t  ssid[32]; uint8_t ssid_len;
	uint8_t  bssid[6]; uint8_t channel; uint8_t band; int8_t rssi;
	uint16_t reserved;
};
struct n1wifi_join {
	uint8_t ssid[32]; uint8_t ssid_len;
	uint8_t flags;              /* N1WIFI_J_BSSID: use bssid below */
	uint8_t bssid[6];
	uint8_t pmk[32];
};
#define N1WIFI_STATUS     _IOR('N', 1, struct n1wifi_status)
#define N1WIFI_LIST       _IOR('N', 2, struct n1wifi_list)
#define N1WIFI_SCAN       _IO('N', 3)
#define N1WIFI_JOIN       _IOW('N', 4, struct n1wifi_join)
#define N1WIFI_DISCONNECT _IO('N', 5)
#define N1WIFI_RADIO      _IOW('N', 6, int)          /* 1 on, 0 off */
```

The header is authoritative; check `status.version == 1`.

Status flags: `UP` 0x1 (firmware alive), `RADIO` 0x2, `SCANNING` 0x4,
`JOINING` 0x8, `CONNECTED` 0x10, `IFNET` 0x20 (n1w0 exists). The SSID,
BSSID and channel in the status are the current network, or the last one
tried when not connected. `rssi` is the link's signal **as of the last
scan** that saw that BSSID (no live link RSSI, see 5).

Security bits: `PRIVACY` 0x1, `RSN` 0x2, `WPA1` 0x4, `PSK` 0x10,
`PSK256` 0x20, `SAE` 0x40, `8021X` 0x80, `CCMP` 0x100 (group and a
pairwise cipher CCMP), `PMF_REQ` 0x200, **`JOINABLE` 0x8000**. Show a lock
when `PRIVACY` or `RSN`; offer "Connect" only when `JOINABLE`, otherwise
"Not supported" (open, WEP, WPA1, WPA3-only, Enterprise, TKIP).
WPA2/WPA3 transition networks (PSK + SAE) are joinable, over WPA2-PSK.

`N1WIFI_LIST` returns the networks seen in the last completed scan
(strongest first, one entry per BSSID, up to 64; the joined BSS is kept even
if a scan missed it). Group by SSID in the UI. A scan takes all 38 channels
(2.4 GHz 1-13, 5 GHz 36-165): roughly 5-10 s.

## 3. Events (devd)

`devctl` notifications, system `N1WIFI`, type `n1w0`:

| subsystem | data |
|---|---|
| `SCAN_DONE` | `count=N scan_gen=G` (`error=E status=0` on failure) |
| `LINK_UP` | `ssid="..." ssid_hex=... bssid=xx:..:xx channel=C` |
| `JOIN_FAILED` | as LINK_UP plus `error=E status=S` |
| `LINK_DOWN` | as LINK_UP (after a disconnect, or a firmware disconnect event) |
| `RADIO` | `state=on` / `state=off` |

`ssid=` is quoted with `"` and `\` escaped and non-printable bytes as `?`;
`ssid_hex=` is exact. Example devd rule:

```
notify 10 {
	match "system"    "N1WIFI";
	match "subsystem" "LINK_UP";
	action "service dhclient restart n1w0";
};
```

The shell can also subscribe to `/var/run/devd.seqpacket.pipe` directly, or
just poll `N1WIFI_STATUS` (cheap) while a scan/join is pending: wait until
`scan_gen` / `join_gen` changes and the `SCANNING` / `JOINING` flag clears.

n1w0 gets `LINK_STATE_UP`/`DOWN` (`if_link_state_change`) with the
connection (devd `system=IFNET subsystem=n1w0 type=LINK_UP`). The stock
devd.conf dhclient rule also matches `media-type "ethernet"`, which n1w0
does not report (no SIOCGIFMEDIA), so use a rule like the one above (or the
zroot `rc.d/n1w0` script) to run dhclient after a join. n1w0 is
created on the first successful join (at boot when the tunables join; else
on the first `N1WIFI_JOIN`); it is never destroyed.

## 4. Joining: passphrase and PMK

The firmware takes a **PMK**, never the passphrase (aurora sends the PMK in
the fixed field and leaves out macOS' passphrase TLV 313). Userland derives
it:

    PMK = PBKDF2-HMAC-SHA1(passphrase, SSID, 4096 iterations, 32 bytes)

(IEEE 802.11 annex J.4; test vector: passphrase `password`, SSID `IEEE` ->
`f42c6fc52df0ebef9ebb4b90b38a5f902e83fe1b135a70e23aed762e9710a12e`.)
In C: OpenSSL `PKCS5_PBKDF2_HMAC_SHA1` (base libcrypto); in Rust: the
`pbkdf2` + `sha1` crates. The passphrase has 8-63 characters. The kernel does
not do this because it has no generic in-kernel PBKDF2 (only GELI's private
copy) and the passphrase is better kept out of the kernel anyway.

Store the PMK, not the passphrase, for known networks (it is equally
secret: it is the key for that SSID). `eclipse-priv` passes it in
`n1wifi_join`; the driver wipes its copies after the join command.

`N1WIFI_JOIN` returns at once. The driver then: drops the current connection
if any (`LINK_DOWN` event), picks the strongest scanned BSS with that SSID
(or the given BSSID), scanning first if the SSID is not in the list, sends
the join and waits up to 15 s for the firmware's result. Then `LINK_UP` or
`JOIN_FAILED`. `join_error`: `ENOENT` not found, `EOPNOTSUPP` security not
supported, `ETIMEDOUT` no result, `EIO` firmware refused (`join_status` has
the firmware's code; a wrong passphrase shows up here or as a timeout).

## 5. What is not there (and why)

From aurora's driver (no other community source exists for N1 Wi-Fi):

- **Open networks**: aurora's `wifi_connect` refuses a connect without a
  PSK; the open-network join layout is not known. Not supported.
- **WPA3-SAE**: aurora (J813 and T6050) sends PSK only; SAE would need the
  host to run SAE (the firmware's macOS path is not ported). WPA3-only
  networks are not joinable; transition networks join with WPA2-PSK.
- WEP, WPA1/TKIP, Enterprise (802.1X): not supported.
- **Live link RSSI**: aurora has no firmware query for it either
  (`wifi_get_station` reports the scan's signal). Command 20
  (getInterfaceStatus) answers, but only its MLO TLVs are decoded and its
  fixed 32-byte part is not known, so it is not used. Rescan to refresh.
- **Radio power**: no command is known (aurora has none; command 7 is power
  save, not RF off). `N1WIFI_RADIO 0` disconnects and makes the driver refuse
  scans and joins; the RF stays as the firmware keeps it. A real radio-off
  must come from the macOS stack (AppleBCMWLAN / the N1 adapter) first.
- Hidden networks: listed as hidden; joining one needs a probe for its SSID,
  not ported.
- Country code (command 9) is not set; the firmware's default applies.

## 6. Boot-time join

Unchanged: loader tunables `hw.apple_n1.ssid` and `hw.apple_n1.pmk`
(64 hex digits; `n1wifi pmk SSID` prints it) join at boot, before
/dev/n1wifi exists. A later `N1WIFI_JOIN` replaces that connection; a
reboot goes back to the tunables. To have the shell manage Wi-Fi alone,
remove the tunables from loader.conf.

## 7. Test tool

```
cd tools/n1wifi && make && make install    # on the Mac; /usr/local/sbin
n1wifi status
n1wifi scan          # waits, then lists; scan -n just starts it
n1wifi list
n1wifi join SSID [passphrase]   # prompts when the passphrase is left out
n1wifi join -k PMKHEX [-b BSSID] SSID
n1wifi disconnect
n1wifi radio on|off
n1wifi pmk SSID [passphrase]
```
