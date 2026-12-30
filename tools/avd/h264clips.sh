#!/bin/sh
# Small H.264 clips made with x264, for vatest.sh and gputest.sh (which
# compare each picture with FFmpeg's software decoding), next to test.sh's.
# Usage: h264clips.sh	(prints their names, from the simplest on)
set -e
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
. "$ROOT/tools/env.sh"
out=$OBJ/avdtest
mkdir -p "$out"

# clip NAME SIZE FRAMES PIXEL-FORMAT PROFILE X264-OPTIONS
clip()
{
	if [ ! -s "$out/$1.h264" ]; then
		ffmpeg -v error -y -f lavfi -i "testsrc2=size=$2:rate=30" \
		    -vf noise=alls=8:allf=t -frames:v "$3" -pix_fmt "$4" \
		    -c:v libx264 -preset medium -profile:v "$5" \
		    -x264-params "$6" "$out/$1.tmp.h264" < /dev/null
		mv "$out/$1.tmp.h264" "$out/$1.h264"
	fi
	echo "$out/$1.h264"
}

clip avc-intra1   640x480   1 yuv420p baseline keyint=1
clip avc-intra    640x480   5 yuv420p main     keyint=1
clip avc-base     640x480  30 yuv420p baseline ref=1
clip avc-refs     640x480  30 yuv420p baseline ref=5
clip avc-p        640x480  30 yuv420p main     bframes=0:weightp=0
clip avc-b        640x480  30 yuv420p main     bframes=3:b-pyramid=none:weightp=0:weightb=0
clip avc-pyramid  640x480  30 yuv420p main     bframes=4:b-pyramid=normal:ref=6
clip avc-temporal 640x480  30 yuv420p main     bframes=3:direct=temporal
clip avc-weighted 640x480  30 yuv420p main     bframes=3:weightp=2:weightb=1
clip avc-cavlc    640x480  30 yuv420p high     bframes=3:cabac=0
clip avc-slices   640x480  30 yuv420p high     bframes=3:slices=4
clip avc-cavlcsl  640x480  30 yuv420p high     bframes=3:cabac=0:slices=5
clip avc-high     640x480  30 yuv420p high     bframes=3:8x8dct=1
clip avc-scaling  640x480  30 yuv420p high     bframes=3:8x8dct=1:cqm=jvt
clip avc-odd      854x482  30 yuv420p high     bframes=3
clip avc-deblock  640x480  30 yuv420p high     bframes=3:deblock=3,-2
clip avc-noblock  640x480  30 yuv420p high     bframes=3:no-deblock=1
clip avc-openintra 640x480 30 yuv420p high     bframes=3:keyint=8:open-gop=1:intra-refresh=0
clip avc-ten      640x480  30 yuv420p10le high10 bframes=3
clip avc-tencavlc 854x482  30 yuv420p10le high10 bframes=3:cabac=0:slices=3
clip avc-hd       1920x1080 30 yuv420p high    bframes=3
clip avc-hd10     1920x1080 30 yuv420p10le high10 bframes=3:cqm=jvt
clip avc-uhd      3840x2160 15 yuv420p high    bframes=3
