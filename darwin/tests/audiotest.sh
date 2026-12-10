#!/bin/sh
# Builds audiotest and runs it, checking with pactl that its stream shows up
# on the host's pulse server while it plays (silence).
set -e
cd "$(dirname "$0")"
ROOT=$(cd ../.. && pwd)
. "$ROOT/tools/env.sh"
SDK=$DARWIN_SDK
R=/compat/darwin
clang19 -target arm64-apple-macos11 -isysroot $SDK -O1 \
    -F$SDK/System/Library/Frameworks/CoreServices.framework/Frameworks \
    -F$SDK/System/Library/Frameworks/ApplicationServices.framework/Frameworks \
    -c audiotest.c -o audiotest.o
ld64.lld19 -arch arm64 -platform_version macos 11.0 11.0 -syslibroot $R \
    -F$R/System/Library/Frameworks -o audiotest audiotest.o \
    -framework AudioToolbox -framework CoreAudio -framework CoreFoundation \
    -lSystem
rm -f audiotest.o

OUT=$(mktemp)
./audiotest 2 > "$OUT" 2>&1 &
PID=$!
i=0
until grep -q playing "$OUT" || [ $i -ge 50 ]; do sleep 0.1; i=$((i + 1)); done
sleep 0.5
STREAMS=$(pactl list sink-inputs 2>/dev/null | grep -ci 'audiotest' || true)
wait $PID || true
cat "$OUT"
rm -f "$OUT"
if [ "${STREAMS:-0}" -gt 0 ]; then
	echo "ok: the host's pulse server lists the stream"
else
	echo "FAIL: no audiotest stream on the host's pulse server"
fi
