#!/bin/sh
# exitloop.sh N: launch Hyprland like the user, open foot, SUPER+M, check for the DCP fault.
for i in $(jot $1); do
	rm -rf /tmp/xdg; mkdir -m 700 /tmp/xdg; cd
	XDG_RUNTIME_DIR=/tmp/xdg nohup dbus-run-session start-hyprland > /tmp/hypr.log 2>&1 < /dev/null &
	sleep 15
	sudo ~/m5desk/vkbd k:LEFTMETA+Q s:3000 t:ls\\n s:1000 k:LEFTMETA+M
	sleep 8
	f=$(dmesg | grep -c "STT mismatch\|DCP has crashed")
	c=$(sudo ~/m5desk/scanout-dump /tmp/x.ppm 2>&1 | head -1)
	echo "run $i: faults=$f  $c"
	[ "$f" -gt 0 ] && break
	pkill -f start-hyprland; sleep 2
done
