#!/bin/sh
# Builds darwin-video-host, a FreeBSD program (not Darwin's), with the base
# system's compiler and FFmpeg's packaged libraries (multimedia/ffmpeg).
# Usage: sh darwin/pvvideo/build.sh	(writes darwin/pvvideo/darwin-video-host)
set -e
cd "$(dirname "$0")"
ROOT=$(cd ../.. && pwd)
# -Wno-four-char-constants: message types are written as 'dfrm'
/usr/bin/cc -O2 -Wall -Wextra -Wno-unused-parameter -Wno-multichar \
    -Wno-four-char-constants \
    -I"$ROOT/freebsd/src/sys" -I/usr/local/include \
    -o darwin-video-host darwin-video-host.c \
    -L/usr/local/lib -lavcodec -lavutil -lpthread
