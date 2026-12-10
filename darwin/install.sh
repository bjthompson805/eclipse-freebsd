#!/bin/sh
# Install the Darwin layer built by darwin/build.sh into the Darwin root
# ($DARWIN_ROOT, /compat/darwin), as root, for one user:
#   - Darling's install (DESTDIR install, then copied over the root: files
#     only added or replaced, never deleted)
#   - the Mach-O host libraries and Indium into usr/lib/native
#   - launchd's overrides: memberd disabled (it must run as root and
#     respawns forever as the user; nothing here uses it)
#   - the darwin rc.d service (system/rc.d/darwin) and its rc.conf lines
# Usage: darwin/install.sh USER
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
. "$ROOT/tools/env.sh"
user=${1:?usage: darwin/install.sh USER (the user launchd runs as)}
[ "$(id -u)" = 0 ] || { echo "run as root" >&2; exit 1; }
id "$user" > /dev/null

stage=$OBJ/darling-stage
rm -rf "$stage"
DESTDIR=$stage ninja -C "$DARLING_BUILD" install > "$LOGS/darling-install.txt" 2>&1 ||
    { tail -30 "$LOGS/darling-install.txt"; exit 1; }
mkdir -p "$DARWIN_ROOT"
(cd "$stage/usr/local/libexec/darling" && tar -cf - .) | (cd "$DARWIN_ROOT" && tar -xpf -)
if [ -d "$NATIVE_STAGE/usr/lib/native" ]; then
	mkdir -p "$DARWIN_ROOT/usr/lib/native"
	(cd "$NATIVE_STAGE/usr/lib/native" && find . -name '*.dylib' | tar -cf - -T -) |
	    (cd "$DARWIN_ROOT/usr/lib/native" && tar -xpf -)
fi

# launchd runs as the user, so its database is the user's.
db=$DARWIN_ROOT/private/var/db/launchd.db
mkdir -p "$db/com.apple.launchd"
[ -f "$db/com.apple.launchd/overrides.plist" ] ||
    cp "$ROOT/darwin/root/private/var/db/launchd.db/com.apple.launchd/overrides.plist" \
	"$db/com.apple.launchd/"
chown -R "$user:$(id -gn "$user")" "$db"
chmod 600 "$db/com.apple.launchd/overrides.plist"

install -m 555 "$ROOT/system/rc.d/darwin" /usr/local/etc/rc.d/darwin
sysrc darwin_enable=YES darwin_user="$user" > /dev/null
echo "== Darwin root in $DARWIN_ROOT; start it with: service darwin start"
