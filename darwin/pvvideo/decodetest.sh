#!/bin/sh
# darwin-video-host's decoding tried without macOS (decodetest.c), with movies made
# of tools/avd's clips and one with film grain.
# Usage: sh darwin/pvvideo/decodetest.sh [FILE.mp4 ...]
set -e
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
. "$ROOT/tools/env.sh"
out=$OBJ/avdtest/movies
mkdir -p "$out"
/usr/bin/cc -O2 -Wall -Wno-multichar -Wno-four-char-constants \
    -I"$ROOT/freebsd/src/sys" -I/usr/local/include \
    -o "$out/decodetest" "$ROOT/darwin/pvvideo/decodetest.c" \
    -L/usr/local/lib -lavformat -lavcodec -lavutil -lpthread
if [ $# -eq 0 ]; then
	for f in avc-b.h264 avc-hd.h264 b.h265 vp9-p.ivf vp9-altref.ivf \
	    vp9-layers.ivf vp9-ten.ivf vp9-hd.ivf vp9-uhd10.ivf av1-b.ivf \
	    av1-svt.ivf av1-svtten.ivf av1-superres.ivf av1-hd10.ivf \
	    av1-uhd.ivf; do
		m=$out/${f%.*}.mp4
		tag=
		[ "${f##*.}" != h265 ] || tag="-tag:v hvc1"
		[ -s "$m" ] || ffmpeg -v error -y -i "$OBJ/avdtest/$f" \
		    -c copy $tag "$m" < /dev/null
		set -- "$@" "$m"
	done
	m=$out/grain.mp4
	[ -s "$m" ] || ffmpeg -v error -y -f lavfi \
	    -i testsrc2=size=640x480:rate=30 -frames:v 30 \
	    -pix_fmt yuv420p10le -c:v libsvtav1 -preset 8 -crf 35 \
	    -svtav1-params film-grain=20 "$m" < /dev/null 2> /dev/null
	set -- "$@" "$m"
fi
exec "$out/decodetest" "$@"
