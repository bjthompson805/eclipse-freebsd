#!/bin/sh
# The video decoder's pictures on the GPU without a copy: FFmpeg decodes
# through VA-API, Vulkan imports the picture's dma-buf, and what comes back
# is compared with software decoding, by each picture's MD5.
# Usage: gputest.sh DRIVER-DIRECTORY FILE ...
#   DRIVER-DIRECTORY has v4l2_request_drv_video.so
#   direct: the CPU reads the imported picture through Vulkan
#   shader: the GPU reads it; compared with the same shader's result for a
#           picture that was uploaded
# Needs avddmabuf.ko. As a user of the group video.
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
. "$ROOT/tools/env.sh"
[ $# -ge 2 ] || { echo "usage: gputest.sh DRIVER-DIRECTORY FILE ..." >&2; exit 2; }
export LIBVA_DRIVERS_PATH=$1 LIBVA_DRIVER_NAME=v4l2_request
shift
frames=${GPUTEST_FRAMES:-30}
gpu=/dev/dri/renderD128
# (one that changes the size: the others put their result into the decoder's
# surfaces, which the decoder then refuses to use)
shader=transpose_vulkan
t=$(mktemp -d "$OBJ/avdtest/gpu.XXXXXX") || exit 1
trap 'rm -rf "$t"' EXIT

sums()
{
	grep -v '^#' | awk '{ print $NF }'
}

hw()		# FILE FORMAT FILTER
{
	timeout 60 ffmpeg -v error -init_hw_device drm=dr:$gpu \
	    -init_hw_device vaapi=va@dr -init_hw_device vulkan=vk@dr \
	    -hwaccel vaapi -hwaccel_device va -hwaccel_output_format vaapi \
	    -i "$1" -map 0:v:0 -frames:v "$frames" -filter_hw_device vk \
	    -vf "hwmap=derive_device=vulkan,format=vulkan,$3hwdownload,format=$2" \
	    -f framemd5 - 2> "$t/err" < /dev/null | sums
}

sw()		# FILE FORMAT FILTER
{
	ffmpeg -v error -init_hw_device drm=dr:$gpu \
	    -init_hw_device vulkan=vk@dr -filter_hw_device vk -i "$1" \
	    -map 0:v:0 -frames:v "$frames" -vf "format=$2$3" \
	    -f framemd5 - 2> /dev/null < /dev/null | sums
}

bad=0
for f; do
	fmt=nv12
	[ "$(ffprobe -v error -select_streams v:0 -show_entries \
	    stream=pix_fmt -of csv=p=0 "$f")" = yuv420p ] || fmt=p010le
	for how in direct shader; do
		if [ $how = direct ]; then
			hw "$f" $fmt "" > "$t/hw"
			sw "$f" $fmt "" > "$t/sw"
		else
			hw "$f" $fmt "$shader," > "$t/hw"
			sw "$f" $fmt ",hwupload,$shader,hwdownload,format=$fmt" \
			    > "$t/sw"
		fi
		n=$(wc -l < "$t/sw" | tr -d ' ')
		if [ "$n" -gt 0 ] && cmp -s "$t/hw" "$t/sw"; then
			echo "${f##*/} $how: $n pictures, the same"
		else
			echo "${f##*/} $how: NOT the same ($(diff "$t/hw" \
			    "$t/sw" | grep -c '^>') of $n)"
			grep -v 'libva-v4l2request: \(detected\|decoding\|using\)' \
			    "$t/err" | sort | uniq -c | head -5
			bad=1
		fi
	done
done
exit $bad
