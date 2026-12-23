#!/bin/sh
# Runs fsidtest unjailed, then as root in a jail on the Darling root with
# the default enforce_statfs (2), where FreeBSD clears f_fsid and darwin.ko
# must fill it in.  Build fsidtest first: sh semtest.sh fsidtest.
set -e
cd "$(dirname "$0")"
ROOT=$(cd ../.. && pwd)
. "$ROOT/tools/env.sh"
J=fsidtest
T=$DARLING_ROOT/private/tmp/fsidtest.$$
rc=0
./fsidtest || rc=1
jls -j $J > /dev/null 2>&1 && sudo jail -r $J
sudo jail -c name=$J path="$DARLING_ROOT" host.hostname=$J persist
sudo cp fsidtest "$T"
sudo jexec $J "${T#$DARLING_ROOT}" jail || rc=1
sudo jail -r $J
sudo rm -f "$T"
exit $rc
