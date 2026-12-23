#!/bin/sh
# Print the WPA2 pairwise master key for a network, which apple_n1 takes as
# the hw.apple_n1.pmk loader tunable (with hw.apple_n1.ssid). It is
# PBKDF2-HMAC-SHA1(passphrase, SSID, 4096 rounds, 32 bytes), as in IEEE
# 802.11i; the passphrase itself never goes into loader.conf.
# Usage: wifi-pmk.sh SSID   (reads the passphrase from the terminal)
set -eu
ssid=${1:?usage: wifi-pmk.sh SSID}
stty -echo 2>/dev/null || :
printf 'Passphrase for %s: ' "$ssid" >&2
read -r pass
stty echo 2>/dev/null || :
echo >&2
SSID=$ssid PASS=$pass python3 -I -c '
import hashlib, os
print(hashlib.pbkdf2_hmac("sha1", os.environ["PASS"].encode(), os.environ["SSID"].encode(), 4096, 32).hex())'
