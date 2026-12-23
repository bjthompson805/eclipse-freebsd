#!/bin/sh
f() { echo "$1: faults=$(dmesg | grep -c 'STT mismatch') crash=$(dmesg | grep -c 'DCP has crashed') $(sudo ~/m5desk/scanout-dump /tmp/x.ppm 2>&1 | head -1 | cut -c1-40)"; }
rm -rf /tmp/xdg; mkdir -m 700 /tmp/xdg; cd
f boot
XDG_RUNTIME_DIR=/tmp/xdg nohup dbus-run-session start-hyprland > /tmp/hypr.log 2>&1 < /dev/null &
sleep 15; f launched
sudo ~/m5desk/vkbd k:LEFTMETA+Q; sleep 4; f foot
sudo ~/m5desk/vkbd t:ls\\n; sleep 2; f typed
sudo ~/m5desk/vkbd k:LEFTMETA+M; sleep 1; f exit1s
sleep 7; f exit8s
