#!/bin/sh
# The video decoder's test: small H.265 clips made with x265, each picture
# decoded by apple_avd(4) and compared with FFmpeg's software decoding.
# Usage: test.sh [-c] [CLIP ...]	(as a user who can sudo; default: all)
#   -c   only make the clips and go through them without the decoder
#
# From the simplest on: the first that fails ends it, as the driver gives
# the decoder up then (its messages are in dmesg; load the module again).
set -e
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
. "$ROOT/tools/env.sh"
out=$OBJ/avdtest
mkdir -p "$out"
check=false
[ "${1:-}" != -c ] || { check=true; shift; }
make -s -C "$ROOT/tools/avd" MAKEOBJDIR="$out" > "$LOGS/avdtest.txt" 2>&1 ||
    { tail -20 "$LOGS/avdtest.txt"; exit 1; }

# clip NAME SIZE FRAMES PIXEL-FORMAT X265-OPTIONS
clip()
{
	local raw=nv12

	case " $want " in *" $1 "*|"  ") ;; *) return 0 ;; esac
	[ "$4" = yuv420p ] || raw=p010le
	if [ ! -s "$out/$1.yuv" ]; then
		ffmpeg -v error -y -f lavfi -i "testsrc2=size=$2:rate=30" \
		    -vf noise=alls=8:allf=t -frames:v "$3" -pix_fmt "$4" \
		    -c:v libx265 -preset medium \
		    -x265-params "log-level=error:$5" "$out/$1.h265"
		ffmpeg -v error -y -i "$out/$1.h265" -pix_fmt $raw \
		    -f rawvideo "$out/$1.yuv"
	fi
	printf '%s: ' "$1"
	if $check; then
		"$out/avdtest" -n 0 "$out/$1.h265" "$out/$1.yuv"
	else
		sudo "$out/avdtest" "$out/$1.h265" "$out/$1.yuv"
	fi
}

want="$*"
clip intra1    640x480   1 yuv420p     keyint=1:wpp=0
clip intra     640x480   5 yuv420p     keyint=1:wpp=0
clip p         640x480  30 yuv420p     bframes=0:wpp=0:weightp=0
clip b         640x480  30 yuv420p     bframes=4:b-pyramid=1:wpp=0
clip weighted  640x480  30 yuv420p     bframes=3:weightp=1:weightb=1:wpp=0
clip wpp       640x480  30 yuv420p     bframes=3:wpp=1
clip slices    640x480  30 yuv420p     bframes=3:slices=4:wpp=1
clip scaling   640x480  30 yuv420p     bframes=3:scaling-list=default:wpp=0
clip odd       854x482  30 yuv420p     bframes=3
clip ten       640x480  30 yuv420p10le bframes=3
# deblocking alone, with others' choices of strength, and none
clip deblock   640x480  30 yuv420p     bframes=3:sao=0:strong-intra-smoothing=0
clip strength  640x480  30 yuv420p     bframes=3:sao=0:strong-intra-smoothing=0:deblock=3,-2
clip nodeblock 640x480  30 yuv420p     bframes=3:deblock=0:strong-intra-smoothing=0
clip hd        1920x1080 30 yuv420p    bframes=3
clip hd10      1920x1080 30 yuv420p10le bframes=3
