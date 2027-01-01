#!/bin/sh
# Builds darwin-fairplay-host, a FreeBSD program (not Darwin's), with the base
# system's compiler.
# Usage: sh darwin/fairplay/build.sh	(writes darwin/fairplay/darwin-fairplay-host)
set -e
cd "$(dirname "$0")"
ROOT=$(cd ../.. && pwd)
/usr/bin/cc -O1 -g -Wall -Wextra -Wno-unused-parameter \
    -I"$ROOT/freebsd/src/sys" \
    -o darwin-fairplay-host darwin-fairplay-host.c extract.c -lpthread
