#!/bin/sh
# Runs ON the Mac via: ssh you@<mac> sh -s < tools/firmware/macos_grab_bt.sh > dl/macos-bt/grab.tgz
# Bluetooth reference grab: bluetoothd, its config/firmware, logs. Read-only apart from /tmp.
G=/tmp/m5bt; rm -rf $G; mkdir -p $G
cp /usr/sbin/bluetoothd $G/ 2>/dev/null
otool -L /usr/sbin/bluetoothd > $G/bluetoothd-libs.txt 2>&1
for p in /System/Library/Bluetooth* /usr/share/firmware/bluetooth* /usr/share/firmware/wifi* \
         /System/Library/PrivateFrameworks/Bluetooth*.framework /System/Library/PrivateFrameworks/CoreBluetooth*.framework \
         /System/Library/LaunchDaemons/com.apple.bluetooth*.plist /Library/Preferences/com.apple.Bluetooth.plist; do
  [ -e "$p" ] && echo "$p"
done > $G/paths.txt
tar cf $G/bt-files.tar $(cat $G/paths.txt) 2>/dev/null
find /System/Library /usr/libexec /usr/sbin -iname '*bluetooth*' -maxdepth 4 2>/dev/null > $G/find-bt.txt
log show --predicate 'subsystem BEGINSWITH "com.apple.bluetooth"' --last 30m --info --debug > $G/bt-log.txt 2>&1
log show --predicate 'process == "bluetoothd" OR process == "kernel" AND eventMessage CONTAINS[c] "hci"' --last 30m --info --debug > $G/bt-log-proc.txt 2>&1
system_profiler SPBluetoothDataType > $G/sp-bt.txt 2>&1
ioreg -l -w0 -r -n bluetooth > $G/ioreg-bt.txt 2>&1
ioreg -l -w0 | grep -i -E 'bluetooth|centauri' > $G/ioreg-bt-grep.txt 2>&1
which PacketLogger btlogd 2>/dev/null > $G/tools.txt; ls /Applications /Applications/Utilities >> $G/tools.txt 2>&1
cd /tmp && tar czf - m5bt && rm -rf $G
