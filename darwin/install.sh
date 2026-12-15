#!/bin/sh
# Install the Darling root built by darwin/build.sh ($DARLING_ROOT,
# /compat/darling), as root, for one user:
#   - Darling's install (DESTDIR install, then copied over the root: files
#     only added or replaced, never deleted)
#   - the Mach-O host libraries and Indium into usr/lib/native
#   - launchd's overrides: memberd disabled (it must run as root and
#     respawns forever as the user; nothing here uses it)
#   - the darwin rc.d service (system/rc.d/darwin) and its rc.conf lines
# Usage: darwin/install.sh [-r] USER
#   -r  the root only, into $DARLING_ROOT (set it for a scratch root, e.g.
#       to check that a fresh install matches /compat/darling): no rc.d
#       service, no rc.conf lines
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
. "$ROOT/tools/env.sh"
root_only=false
if [ "${1:-}" = -r ]; then
	root_only=true
	shift
fi
user=${1:?usage: darwin/install.sh [-r] USER (the user launchd runs as)}
[ "$(id -u)" = 0 ] || { echo "run as root" >&2; exit 1; }
id "$user" > /dev/null

stage=$OBJ/darling-stage
rm -rf "$stage"
DESTDIR=$stage ninja -C "$DARLING_BUILD" install > "$LOGS/darling-install.txt" 2>&1 ||
    { tail -30 "$LOGS/darling-install.txt"; exit 1; }
mkdir -p "$DARLING_ROOT"
(cd "$stage/usr/local/libexec/darling" && tar -cf - .) | (cd "$DARLING_ROOT" && tar -xpf -)
if [ -d "$NATIVE_STAGE/usr/lib/native" ]; then
	mkdir -p "$DARLING_ROOT/usr/lib/native"
	(cd "$NATIVE_STAGE/usr/lib/native" && find . -name '*.dylib' | tar -cf - -T -) |
	    (cd "$DARLING_ROOT/usr/lib/native" && tar -xpf -)
fi

# launchd runs as the user, so its database is the user's.
db=$DARLING_ROOT/private/var/db/launchd.db
mkdir -p "$db/com.apple.launchd"
[ -f "$db/com.apple.launchd/overrides.plist" ] ||
    cp "$ROOT/darwin/root/private/var/db/launchd.db/com.apple.launchd/overrides.plist" \
	"$db/com.apple.launchd/"
chown -R "$user:$(id -gn "$user")" "$db"
chmod 600 "$db/com.apple.launchd/overrides.plist"

if $root_only; then
	echo "== Darling root in $DARLING_ROOT (root only: no service installed)"
	exit 0
fi
install -m 555 "$ROOT/system/rc.d/darwin" /usr/local/etc/rc.d/darwin
sysrc darwin_enable=YES darwin_user="$user" > /dev/null
echo "== Darling root in $DARLING_ROOT; start it with: service darwin start"
