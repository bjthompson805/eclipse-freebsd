#!/bin/sh
# Small VP9 clips made with libvpx, for vatest.sh and gputest.sh (which
# compare each picture with FFmpeg's software decoding), next to test.sh's.
# Usage: vp9clips.sh	(prints their names, from the simplest on)
set -e
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
. "$ROOT/tools/env.sh"
out=$OBJ/avdtest
mkdir -p "$out"

# clip NAME SIZE FRAMES PIXEL-FORMAT LIBVPX-OPTIONS (in the background)
clip()
{
	local name=$1 size=$2 frames=$3 fmt=$4

	shift 4
	echo "$out/$name.ivf"
	[ ! -s "$out/$name.ivf" ] || return 0
	{
		ffmpeg -v error -y -f lavfi -i "testsrc2=size=$size:rate=30" \
		    -vf noise=alls=8:allf=t -frames:v "$frames" \
		    -pix_fmt "$fmt" -c:v libvpx-vp9 -deadline good \
		    -cpu-used 5 -threads 4 "$@" "$out/$name.tmp.ivf" \
		    < /dev/null &&
		mv "$out/$name.tmp.ivf" "$out/$name.ivf"
	} &
}

# The same in two passes: only then libvpx makes frames that aren't shown
# (alternate references) and predicts from two at once.
clip2()
{
	local name=$1 size=$2 frames=$3 fmt=$4 pass

	shift 4
	echo "$out/$name.ivf"
	[ ! -s "$out/$name.ivf" ] || return 0
	{
		for pass in 1 2; do
			ffmpeg -v error -y -f lavfi \
			    -i "testsrc2=size=$size:rate=30" \
			    -vf noise=alls=8:allf=t -frames:v "$frames" \
			    -pix_fmt "$fmt" -c:v libvpx-vp9 -deadline good \
			    -cpu-used 2 -threads 4 "$@" -pass $pass \
			    -passlogfile "$out/$name" "$out/$name.tmp.ivf" \
			    < /dev/null || exit
		done
		rm -f "$out/$name"-*.log
		mv "$out/$name.tmp.ivf" "$out/$name.ivf"
	} &
}

noalt="-auto-alt-ref 0 -lag-in-frames 0"
clip vp9-intra1   640x480   1 yuv420p -b:v 2M
clip vp9-intra    640x480   5 yuv420p -b:v 4M -g 1
clip vp9-fixed    640x480  30 yuv420p -b:v 1M $noalt -error-resilient default
clip vp9-parallel 640x480  30 yuv420p -b:v 1M $noalt -frame-parallel 1
clip vp9-p        640x480  30 yuv420p -b:v 1M $noalt -frame-parallel 0
clip vp9-keys     640x480  40 yuv420p -b:v 1M -g 8
wait
clip2 vp9-altref  640x480  60 yuv420p -b:v 1M -auto-alt-ref 1 -lag-in-frames 25
clip2 vp9-layers  640x480  60 yuv420p -b:v 1M -auto-alt-ref 6 -lag-in-frames 25
clip2 vp9-altseg  854x480  60 yuv420p -b:v 1M -auto-alt-ref 1 \
	-lag-in-frames 25 -aq-mode 2 -tile-columns 1
clip2 vp9-althd10 1920x1080 40 yuv420p10le -profile:v 2 -b:v 4M \
	-auto-alt-ref 6 -lag-in-frames 25 -tile-columns 2
wait
clip vp9-seg1     640x480  30 yuv420p -b:v 1M -aq-mode 1
clip vp9-seg2     640x480  30 yuv420p -b:v 1M -aq-mode 2
clip vp9-seg3     640x480  60 yuv420p -b:v 500k -aq-mode 3 $noalt \
	-deadline realtime -cpu-used 7
clip vp9-lossless 640x480  10 yuv420p -lossless 1
clip vp9-lowq     640x480  30 yuv420p -b:v 100k
clip vp9-sharp    640x480  30 yuv420p -b:v 1M -sharpness 6
clip vp9-small    64x64    30 yuv420p -b:v 100k
clip vp9-odd      853x481  30 yuv420p -b:v 1M
clip vp9-ten      640x480  30 yuv420p10le -profile:v 2 -b:v 1M
clip vp9-tenodd   854x482  30 yuv420p10le -profile:v 2 -b:v 1M -aq-mode 2
wait
clip vp9-cols     1280x720 30 yuv420p -b:v 2M -tile-columns 2
clip vp9-rows     1280x720 30 yuv420p -b:v 2M -tile-columns 1 -tile-rows 2
wait
clip vp9-hd       1920x1080 30 yuv420p -b:v 5M -tile-columns 2
clip vp9-hd10     1920x1080 30 yuv420p10le -profile:v 2 -b:v 5M -tile-columns 2
wait
clip vp9-uhd      3840x2160 15 yuv420p -b:v 15M -tile-columns 4
wait
clip vp9-uhd10    3840x2160 10 yuv420p10le -profile:v 2 -b:v 15M \
	-tile-columns 4 -tile-rows 1
wait
