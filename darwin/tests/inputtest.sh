#!/bin/sh
# Builds inputtest and runs it on Hyprland, feeding it input: wtype (virtual
# keyboard) types a, A (with shift) and Return into the focused window,
# wlrctl (virtual pointer) moves across it and clicks. hyprctl's
# sendshortcut and movecursor don't reach a client as key or motion
# events. Needs the wtype and wlrctl packages. Takes the real pointer and
# focus for a moment.
set -e
cd "$(dirname "$0")"
ROOT=$(cd ../.. && pwd)
. "$ROOT/tools/env.sh"
SDK=$DARWIN_SDK
R=/compat/darwin
clang19 -target arm64-apple-macos11 -isysroot $SDK -fobjc-arc -O1 \
    -F$SDK/System/Library/Frameworks/CoreServices.framework/Frameworks \
    -F$SDK/System/Library/Frameworks/ApplicationServices.framework/Frameworks \
    -c inputtest.m -o inputtest.o
ld64.lld19 -arch arm64 -platform_version macos 11.0 11.0 -syslibroot $R \
    -F$R/System/Library/Frameworks -o inputtest inputtest.o \
    -framework AppKit -framework Foundation -lSystem -lobjc
rm -f inputtest.o

hc() { hyprctl dispatch "$@" > /dev/null || true; }

OUT=$(mktemp)
./inputtest 8 > "$OUT" 2>&1 &
PID=$!
i=0
until grep -q ready "$OUT" || [ $i -ge 50 ]; do sleep 0.1; i=$((i + 1)); done
sleep 1
W='title:^(inputtest)$'
hc focuswindow "$W"
sleep 0.3
wtype a
sleep 0.2
wtype -M shift a -m shift
sleep 0.2
wtype A
sleep 0.2
wtype -k Return
sleep 0.2
# into the window (its position and size from hyprctl), then move and click
GEOM=$(hyprctl clients | awk '/title: inputtest$/ {f=1} f && /at:/ {a=$2} f && /size:/ {s=$2; print a" "s; exit}')
X=${GEOM%%,*}; REST=${GEOM#*,}; Y=${REST%% *}; S=${GEOM#* }
SW=${S%%,*}; SH=${S#*,}
hc movecursor $((X + SW / 3)) $((Y + SH / 2))
sleep 0.2
for i in 1 2 3 4 5; do
	wlrctl pointer move 10 8
	sleep 0.1
done
wlrctl pointer click left
sleep 0.3
wait $PID || true
grep -v 'implemented in both' "$OUT"
rm -f "$OUT"
