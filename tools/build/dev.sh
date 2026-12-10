#!/bin/sh
# Edit → test in one command: incremental kernel build, then one hands-off boot on the M5.
# Usage: dev.sh            (TAIL=n for more console lines)
set -e
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
sh "$ROOT/tools/build/kbuild.sh"
sh "$ROOT/tools/hv/run.sh"
