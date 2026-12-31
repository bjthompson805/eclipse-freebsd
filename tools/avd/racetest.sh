#!/bin/sh
# Streams that come and go while the decoder is reset after damaged ones, for
# about a minute: SECONDS (default 45) of each.  A register of the decoder's
# or its DART's that is touched during a reset stops the machine, without a
# panic (apple_avd.c's dart_lock; it did on 2026-12-30), so save your work.
# Usage: racetest.sh DRIVER-DIRECTORY [SECONDS]
#   DRIVER-DIRECTORY has v4l2_request_drv_video.so
# Needs the clips of h264clips.sh and vp9clips.sh.  $OBJ/logs/racetest.txt
# has what was reached, on the disk each second.
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
. "$ROOT/tools/env.sh"
[ $# -ge 1 ] || { echo "usage: racetest.sh DRIVER-DIRECTORY [SECONDS]" >&2; exit 2; }
export LIBVA_DRIVERS_PATH=$1 LIBVA_DRIVER_NAME=v4l2_request
clips=$OBJ/avdtest
log=$OBJ/logs/racetest.txt
out=$(mktemp -d "$clips/race.XXXXXX")
trap 'rm -rf "$out"' EXIT
trap 'exit 1' INT TERM
end=$(($(date +%s) + ${2:-45}))

decode()	# FILE FRAMES
{
	timeout -k 5 20 ffmpeg -v quiet -threads 1 -hwaccel vaapi \
	    -hwaccel_device /dev/dri/renderD128 \
	    -hwaccel_output_format vaapi -i "$1" -map 0:v:0 -frames:v "$2" \
	    -vf hwdownload,format=nv12 -f framemd5 - 2> /dev/null |
	    grep -v '^#'
}

damage()	# FILE COPY
{
	python3 -I - "$1" "$2" <<'EOF'
import random, sys
d = bytearray(open(sys.argv[1], "rb").read())
r = random.Random(1)
for _ in range(20):
    d[r.randrange(400, len(d))] = r.randrange(256)
open(sys.argv[2], "wb").write(d)
EOF
}

damage "$clips/vp9-p.ivf" "$out/bad.ivf"
damage "$clips/avc-b.h264" "$out/bad.h264"
decode "$clips/avc-base.h264" 5 > "$out/good"
[ "$(wc -l < "$out/good")" -eq 5 ] || { echo "the decoder isn't there" >&2; exit 1; }

# two with damaged streams, three with short good ones
for f in bad.ivf bad.h264; do
	while [ "$(date +%s)" -lt $end ]; do
		decode "$out/$f" 30 > /dev/null
		echo >> "$out/bad.count"
	done &
done
for i in 1 2 3; do
	while [ "$(date +%s)" -lt $end ]; do
		decode "$clips/avc-base.h264" 5 | cmp -s - "$out/good" ||
		    echo >> "$out/wrong.count"
		echo >> "$out/good.count"
	done &
done
: > "$out/wrong.count"
state()
{
	echo "$(date +%T) restarts $(sysctl -n dev.apple_avd.0.restarts)," \
	    "good streams $(wc -l < "$out/good.count" | tr -d ' ')," \
	    "wrong $(wc -l < "$out/wrong.count" | tr -d ' ')," \
	    "given up $(sysctl -n dev.apple_avd.0.failed)"
}
: > "$log"
while [ "$(date +%s)" -lt $end ]; do
	sleep 1
	state >> "$log" 2> /dev/null
	fsync "$log"
done
wait
state | tee -a "$log"
[ ! -s "$out/wrong.count" ] && [ "$(sysctl -n dev.apple_avd.0.failed)" = 0 ]
