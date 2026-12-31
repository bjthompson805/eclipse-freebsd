#!/bin/sh
# Small AV1 clips made with SVT-AV1 and libaom, for vatest.sh and gputest.sh
# (which compare each picture with FFmpeg's software decoding), next to
# test.sh's.
# Usage: av1clips.sh	(prints their names, from the simplest on)
set -e
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
. "$ROOT/tools/env.sh"
out=$OBJ/avdtest
mkdir -p "$out"

# clip NAME SIZE FRAMES PIXEL-FORMAT ENCODER-OPTIONS (in the background)
clip()
{
	local name=$1 size=$2 frames=$3 fmt=$4

	shift 4
	echo "$out/$name.ivf"
	[ ! -s "$out/$name.ivf" ] || return 0
	{
		ffmpeg -v error -y -f lavfi -i "testsrc2=size=$size:rate=30" \
		    -vf noise=alls=8:allf=t -frames:v "$frames" \
		    -pix_fmt "$fmt" "$@" "$out/$name.tmp.ivf" \
		    < /dev/null 2> /dev/null &&
		mv "$out/$name.tmp.ivf" "$out/$name.ivf"
	} &
}
# The same with aomenc, for what FFmpeg's libaom encoder has no option for.
clipaom()	# NAME SIZE FRAMES AOMENC-OPTIONS
{
	local name=$1 size=$2 frames=$3

	shift 3
	echo "$out/$name.ivf"
	[ ! -s "$out/$name.ivf" ] || return 0
	{
		ffmpeg -v error -y -f lavfi -i "testsrc2=size=$size:rate=30" \
		    -vf noise=alls=8:allf=t -frames:v "$frames" \
		    -pix_fmt yuv420p "$out/$name.tmp.y4m" < /dev/null &&
		aomenc --ivf --cpu-used=6 --threads=4 --target-bitrate=1000 \
		    "$@" -o "$out/$name.tmp.ivf" "$out/$name.tmp.y4m" \
		    > /dev/null 2>&1 &&
		mv "$out/$name.tmp.ivf" "$out/$name.ivf"
		rm -f "$out/$name.tmp.y4m"
	} &
}
aom="-c:v libaom-av1 -cpu-used 6 -row-mt 1 -threads 4 -b:v 1M"
svt="-c:v libsvtav1 -preset 8 -crf 35"

clip av1-intra1   640x480   1 yuv420p $aom
clip av1-intra    640x480   5 yuv420p $aom -g 1
clip av1-p        640x480  30 yuv420p $aom -lag-in-frames 0 -usage realtime
clip av1-b        640x480  60 yuv420p $aom -lag-in-frames 25
clip av1-keys     640x480  40 yuv420p $aom -g 8
clip av1-svt      640x480  60 yuv420p $svt
wait
clip av1-resilient 640x480 30 yuv420p $aom -error-resilience default
clip av1-seg1     640x480  30 yuv420p $aom -aq-mode 1
clip av1-seg3     640x480  60 yuv420p $aom -aq-mode 3 -usage realtime \
	-lag-in-frames 0
clip av1-deltaq   640x480  30 yuv420p $aom \
	-aom-params deltaq-mode=1:delta-lf-mode=1
clip av1-qm       640x480  30 yuv420p $aom -aom-params enable-qm=1
clip av1-lossless 640x480  10 yuv420p -c:v libaom-av1 -cpu-used 6 -crf 0 \
	-aom-params lossless=1
wait
clip av1-screen   640x480  30 yuv420p $aom \
	-aom-params tune-content=screen:enable-palette=1:enable-intrabc=1
clip av1-screen1  640x480   5 yuv420p $aom -g 1 \
	-aom-params tune-content=screen:enable-palette=1:enable-intrabc=1
clipaom av1-superres 640x480 30 --superres-mode=1 --superres-denominator=12 \
	--superres-kf-denominator=12
clipaom av1-superrnd 854x480 30 --superres-mode=2 --tile-columns=1
clip av1-sb128    640x480  30 yuv420p $aom -aom-params sb-size=128
clip av1-sb64     640x480  30 yuv420p $aom -aom-params sb-size=64
clip av1-nocdef   640x480  30 yuv420p $aom \
	-aom-params enable-cdef=0:enable-restoration=0
wait
clip av1-small    64x64    30 yuv420p $aom
clip av1-odd      854x482  30 yuv420p $aom
clip av1-svtodd   850x478  30 yuv420p $svt
clip av1-ten      640x480  60 yuv420p10le $aom -lag-in-frames 25
clip av1-svtten   854x480  60 yuv420p10le $svt
clip av1-reduced  640x480  30 yuv420p $aom -aom-params reduced-tx-type-set=1
wait
# Text that is there more than once: libaom copies blocks within the picture
# (intrabc).
echo "$out/av1-copy.ivf"
if [ ! -s "$out/av1-copy.ivf" ]; then
	ffmpeg -v error -y -f lavfi -i "color=white:size=160x120:rate=30,\
drawtext=text='The quick brown fox 0123':fontsize=12:x=5:y=mod(n*7\,100),\
drawtext=text='abc=def+(1234);':fontsize=11:x=9:y=50:fontcolor=blue" \
	    -vf "split=4[a][b][c][d];[a][b]hstack[t];[c][d]hstack[u];\
[t][u]vstack,split[p][q];[p][q]hstack" -frames:v 5 -pix_fmt yuv420p \
	    "$out/av1-copy.tmp.y4m" < /dev/null
	aomenc --ivf --cpu-used=2 --kf-max-dist=0 --tune-content=screen \
	    --end-usage=q --cq-level=20 -o "$out/av1-copy.tmp.ivf" \
	    "$out/av1-copy.tmp.y4m" > /dev/null 2>&1
	mv "$out/av1-copy.tmp.ivf" "$out/av1-copy.ivf"
	rm -f "$out/av1-copy.tmp.y4m"
fi
clip av1-cols     1280x720 30 yuv420p $aom -tiles 4x1
clip av1-rows     1280x720 30 yuv420p $aom -tiles 2x2
wait
clip av1-hd       1920x1080 60 yuv420p $svt
clip av1-hd10     1920x1080 30 yuv420p10le $svt -svtav1-params tile-columns=2
wait
clip av1-uhd      3840x2160 15 yuv420p $svt -svtav1-params tile-columns=2
clip av1-uhd10    3840x2160 15 yuv420p10le $svt \
	-svtav1-params tile-columns=1:tile-rows=1
wait
