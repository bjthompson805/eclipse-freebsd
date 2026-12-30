#!/bin/sh
# The video decoder as programs use it: FFmpeg through VA-API and the
# v4l2_request driver, against its software decoding, by each picture's MD5.
# Usage: vatest.sh DRIVER-DIRECTORY [FILE ...]
#   DRIVER-DIRECTORY has v4l2_request_drv_video.so
#   FILE: H.265 or H.264 in anything FFmpeg reads (default: the clips of
#   test.sh and h264clips.sh)
#   VATEST_DAMAGE=1: every FILE with bytes changed, too; those only have to
#   leave the decoder working, whatever the pictures look like
# As a user of the group video. The render node only names the GPU, which
# isn't used.
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
. "$ROOT/tools/env.sh"
[ $# -ge 1 ] || { echo "usage: vatest.sh DRIVER-DIRECTORY [FILE ...]" >&2; exit 2; }
export LIBVA_DRIVERS_PATH=$1 LIBVA_DRIVER_NAME=v4l2_request
# (it offers 10-bit H.264 only when asked to)
export LIBVA_V4L2_H264_HIGH10=ffmpeg
shift
out=$OBJ/avdtest
[ $# -gt 0 ] || set -- $(ls "$out"/*.h26[45] | grep -v damaged)
frames=${VATEST_FRAMES:-60}

md5()		# FILE SOFTWARE-FORMAT [hardware]
{
	if [ $# = 3 ]; then
		timeout 60 ffmpeg -v error -hwaccel vaapi \
		    -hwaccel_device /dev/dri/renderD128 \
		    -hwaccel_output_format vaapi -i "$1" -map 0:v:0 \
		    -frames:v "$frames" -vf "hwdownload,format=$2" \
		    -f framemd5 - 2> "$out/va.err"
	else
		ffmpeg -v error -i "$1" -map 0:v:0 -frames:v "$frames" \
		    -pix_fmt "$2" -f framemd5 - 2> /dev/null
	fi | grep -v '^#'
}

bad=0
for f; do
	fmt=nv12
	[ "$(ffprobe -v error -select_streams v:0 -show_entries \
	    stream=pix_fmt -of csv=p=0 "$f")" = yuv420p ] || fmt=p010le
	md5 "$f" $fmt > "$out/sw.md5"
	md5 "$f" $fmt hardware > "$out/hw.md5"
	n=$(wc -l < "$out/sw.md5" | tr -d ' ')
	if [ "$n" -gt 0 ] && cmp -s "$out/sw.md5" "$out/hw.md5"; then
		echo "$(basename "$f"): $n pictures, the same"
	else
		echo "$(basename "$f"): NOT the same" \
		    "($(diff "$out/sw.md5" "$out/hw.md5" | grep -c '^<') of $n)"
		head -5 "$out/va.err"
		bad=1
	fi
	[ "${VATEST_DAMAGE:-0}" = 1 ] || continue
	# (the same bytes each time)
	damaged=$out/damaged.${f##*.}
	for seed in 1 2 3; do
		python3 -I - "$f" "$damaged" $seed <<'EOF'
import random, sys
d = bytearray(open(sys.argv[1], "rb").read())
r = random.Random(int(sys.argv[3]))
for _ in range(20):
    d[r.randrange(400, len(d))] = r.randrange(256)
open(sys.argv[2], "wb").write(d)
EOF
		md5 "$damaged" $fmt hardware > "$out/hw.md5"
		echo "  damaged ($seed): $(wc -l < "$out/hw.md5" | tr -d ' ')" \
		    "pictures; restarts $(sysctl -n dev.apple_avd.0.restarts)"
		[ "$(sysctl -n dev.apple_avd.0.failed)" = 0 ] ||
		    { echo "  the decoder was given up"; exit 1; }
	done
done
exit $bad
