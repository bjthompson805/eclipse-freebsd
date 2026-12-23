#!/bin/sh
# Starts World of Warcraft: Forever's macOS client natively (the Darwin
# layer: mach.ko, darwin.ko and launchd, which the darwin service starts at
# boot). Its output goes to /tmp/wow-macos.log, newest launch only.
# Installed as ~/.local/bin/wow-macos; the menu entry is wow-macos.desktop.
WOW="$HOME/Games/wow/mac-root/_forever_"
LOG=/tmp/wow-macos.log

if ! service darwin status > /dev/null 2>&1; then
	msg="The Darwin layer is not running (start it with: sudo service darwin start)."
	command -v notify-send > /dev/null && notify-send "World of Warcraft" "$msg"
	echo "$msg" >&2
	exit 1
fi
cd "$WOW" || exit 1
ulimit -c 0
exec "./World of Warcraft.app/Contents/MacOS/World of Warcraft" > "$LOG" 2>&1
