#!/bin/sh
# Runs hosttest twice: as the user, unjailed (realhost), and as root in a
# jail made for it on the Darling root (the jail's own host).  The jail
# has no devfs (hosttest needs none, and one mounted on the Darling root
# would change /dev for every Darling program meanwhile).  Afterwards
# hosttest runs unjailed again: the jail's changes must not have reached
# realhost.  Build hosttest first: sh semtest.sh hosttest.
set -e
cd "$(dirname "$0")"
ROOT=$(cd ../.. && pwd)
. "$ROOT/tools/env.sh"
J=hosttest
T=$DARLING_ROOT/private/tmp/hosttest.$$
rc=0
./hosttest || rc=1
jls -j $J > /dev/null 2>&1 && sudo jail -r $J
sudo jail -c name=$J path="$DARLING_ROOT" host.hostname=$J persist
sudo cp hosttest "$T"
sudo jexec $J "${T#$DARLING_ROOT}" jail || rc=1
sudo jail -r $J
sudo rm -f "$T"
./hosttest || rc=1
exit $rc
