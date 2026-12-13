#!/bin/sh
# Runs kauthtest as the user (EPERM), then as root in a jail on the Darling
# root: each jail has its own identity resolver, so the darwin service's
# opendirectoryd (unjailed, the resolver there) is left alone.  Build
# kauthtest first: sh semtest.sh kauthtest.
set -e
cd "$(dirname "$0")"
ROOT=$(cd ../.. && pwd)
. "$ROOT/tools/env.sh"
J=kauthtest
T=$DARLING_ROOT/private/tmp/kauthtest.$$
rc=0
./kauthtest || rc=1
jls -j $J > /dev/null 2>&1 && sudo jail -r $J
sudo jail -c name=$J path="$DARLING_ROOT" host.hostname=$J persist
sudo cp kauthtest "$T"
sudo jexec $J "${T#$DARLING_ROOT}" || rc=1
sudo jail -r $J
sudo rm -f "$T"
exit $rc
