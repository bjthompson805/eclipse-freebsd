#!/bin/sh
# snap.sh NAME: grim (compositor) + scanout-dump (panel) into /tmp/snap/NAME-{g,s}.png
export XDG_RUNTIME_DIR=/tmp/xdg WAYLAND_DISPLAY=wayland-1
mkdir -p /tmp/snap
grim -s 0.5 /tmp/snap/$1-g.png
sudo ~/m5desk/scanout-dump /tmp/snap/$1-s.ppm /dev/dri/card0 2 2>/dev/null
