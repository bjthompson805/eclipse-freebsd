#!/bin/sh
# Build the Darwin layer's packages, which eclipse-setup-darling and
# eclipse-setup-apple-desktop install:
#
#   eclipse-darling        the Darling root, /compat/darling: Darling, the
#                          Mach-O host libraries, and Mesa for Darwin
#   eclipse-apple-desktop  the programs that show the Apple root's desktop
#                          (darwin-display-host, eclipse-darwin-display-agent, apple-open and
#                          apple-desktop), darwin-video-host, which decodes its
#                          videos (with ffmpeg), darwin-fairplay-host, for its
#                          iCloud sign-in, and sepctl, for the Secure
#                          Enclave's driver. The Apple root itself is made on
#                          each Mac from its own macOS, and so is the driver
#                          darwin-fairplay-host runs.
#
# Neither has anything of Apple's closed software in it: the Metal compiler
# and macOS come from the user's own Mac (darwin/transfer.sh).
#
# Usage (on the Mac, not as root): sh tools/pkg/darling.sh [OUT]
# Needs Darling's build (darwin/build.sh, all stages). Writes the packages to
# OUT (default $OBJ/pkg/darling).
set -eu
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
. "$ROOT/tools/env.sh"
. "$ROOT/tools/pkg/lib.sh"
REL=${FREEBSD_RELEASE:-15.2-RELEASE}
ABI=FreeBSD:${REL%%.*}:aarch64
W=$OBJ/pkg/darling-work
OUT=${1:-$OBJ/pkg/darling}
[ "$(uname -p)" = aarch64 ] || die "run this on the Mac (FreeBSD/arm64)"
[ "$(id -u)" != 0 ] || die "run this as a user, not root"
[ -f "$NATIVE_STAGE/usr/lib/native/libindium_agx.dylib" ] ||
    die "no Mesa for Darwin in $NATIVE_STAGE: run darwin/build.sh"
rm -rf "$W" "$OUT"
mkdir -p "$W" "$OUT"
OUT=$(cd "$OUT" && pwd)

step "eclipse-darling: the Darling root"
d=$W/eclipse-darling
mkdir -p "$d/compat" "$d/usr/local/libexec/darwin" "$d/usr/local/share/licenses/eclipse-darling"
sh "$ROOT/darwin/stage.sh" "$d/compat/darling"
[ ! -e "$d/compat/darling/Library/Developer/Toolchains" ] ||
    die "Apple's compiler is in the Darling root; it must not be in the package"
grep -q "Not emptying %s: it is a mount point" "$d/compat/darling/bin/launchctl" ||
    die "this launchctl would empty the host's /tmp (system/rc.d/darwin, darling_tmp)"
install -m 444 "$ROOT/darwin/root/private/var/db/launchd.db/com.apple.launchd/overrides.plist" \
    "$d/usr/local/libexec/darwin/"
install -m 444 "$DARLING/LICENSE" "$DARLING/THIRD-PARTY-NOTICES.md" \
    "$d/usr/local/share/licenses/eclipse-darling/"
ver=1.$(srcversion darwin graphics/mesa)
cat > "$W/eclipse-darling.ucl" <<EOF
name = "eclipse-darling"
version = "$ver"
origin = "emulators/eclipse-darling"
comment = "Darling: runs macOS programs on Eclipse FreeBSD"
desc = "macOS's userland rebuilt from open source (Darling, Apple's open-source libraries), in /compat/darling, with Metal and OpenGL on this Mac's GPU. The darwin service runs it. Set it up with: eclipse-setup-darling. Its source is $WWW."
maintainer = "eclipse-freebsd"
www = "$WWW"
abi = "$ABI"
prefix = "/"
categories = [ emulators ]
licenselogic = "multi"
licenses = [ GPLv3, APSL20, LGPL21+, MIT ]
deps { eclipse-system { origin = "base/eclipse-system", version = "15.2" } }
scripts {
  post-install = <<EOS
# Over a root installed from source, pkg keeps the old files as *.pkgsave;
# only the settings in etc are kept (not another file system's: /tmp is
# mounted in there).
r=\${PKG_ROOTDIR:-}
find "\$r/compat/darling" -xdev -name '*.pkgsave' ! -path '*/private/etc/*' -delete
rm -f "\$r/usr/local/libexec/darwin/overrides.plist.pkgsave"
# The developer folder's link: some programs (Claude Code) read it to see if
# /usr/bin's tools, git for one, are usable. Not a file of the package's: one
# that is there is the user's choice (xcode-select -s).
link=\$r/compat/darling/private/var/db/xcode_select_link
[ -L "\$link" ] || ln -s /Library/Developer/DarlingCLT "\$link"
[ -n "\${ECLIPSE_SETUP:-}\${PKG_UPGRADE:-}" ] ||
    echo "To set up Darling, run: sudo eclipse-setup-darling"
EOS
  pre-deinstall = <<EOS
# Not in an update. The host's /tmp is mounted in the root: it must not be
# there when somebody deletes what is left of it.
# (PKG_ROOTDIR is / on the running system.)
if [ -z "\${PKG_UPGRADE:-}" ] && [ "\${PKG_ROOTDIR:-/}" = / ]; then
	service darwin onestop > /dev/null 2>&1
	umount /compat/darling/private/tmp 2> /dev/null
	! mount -t nullfs | grep -q ' on /compat/darling/private/tmp ' ||
	    echo "Your /tmp is still mounted on /compat/darling/private/tmp (macOS programs are running): restart before you delete /compat/darling."
	[ ! -L /private ] || [ "\$(readlink /private)" != /compat/darling/private ] || rm /private
fi
exit 0
EOS
}
EOF
# The settings in etc are the user's to change.
plist "$d" | sed -E 's|^@\((root,wheel,[0-7]+)\) (/compat/darling/private/etc/.*)$|@config(\1) \2|' \
    > "$W/eclipse-darling.plist"
mkpkg eclipse-darling

step "eclipse-apple-desktop"
a=$W/eclipse-apple-desktop
x=$a/usr/local/libexec/darwin
mkdir -p "$x" "$a/usr/local/bin"
DARLING_ROOT=$d/compat/darling sh "$ROOT/darwin/build.sh" pvgpu
install -m 555 "$ROOT/darwin/pvgpu/darwin-display-host" "$ROOT/darwin/pvgpu/eclipse-darwin-display-agent" \
    "$ROOT/darwin/pvvideo/darwin-video-host" "$ROOT/darwin/fairplay/darwin-fairplay-host" \
    "$ROOT/darwin/apple/apple-open" "$ROOT/tools/sep/sepctl" "$x/"
ln -s ../libexec/darwin/apple-open "$a/usr/local/bin/apple-open"
ln -s ../libexec/darwin/apple-open "$a/usr/local/bin/apple-desktop"
aver=1.$(srcversion darwin/pvgpu darwin/pvvideo darwin/fairplay darwin/apple tools/sep)
# darwin-video-host's libraries
ffver=$(pkg query %v ffmpeg) || die "ffmpeg isn't installed"
cat > "$W/eclipse-apple-desktop.ucl" <<EOF
name = "eclipse-apple-desktop"
version = "$aver"
origin = "emulators/eclipse-apple-desktop"
comment = "macOS's own desktop and apps in windows of the FreeBSD desktop"
desc = "The programs that show the desktop and the windows of the Apple root (/compat/apple), a copy of this Mac's own macOS that runs in a jail. Set it up with: eclipse-setup-apple-desktop TRANSFER. Needs FreeBSD on ZFS."
maintainer = "eclipse-freebsd"
www = "$WWW"
abi = "$ABI"
prefix = "/usr/local"
categories = [ emulators ]
licenselogic = "single"
licenses = [ BSD2CLAUSE ]
deps {
  eclipse-darling { origin = "emulators/eclipse-darling", version = "$ver" }
  ffmpeg { origin = "multimedia/ffmpeg", version = "$ffver" }
}
scripts {
  post-install = <<EOS
r=\${PKG_ROOTDIR:-}
rm -f "\$r/usr/local/bin/apple-open.pkgsave" "\$r/usr/local/bin/apple-desktop.pkgsave" \
    "\$r"/usr/local/libexec/darwin/*.pkgsave
[ -n "\${ECLIPSE_SETUP:-}\${PKG_UPGRADE:-}" ] || {
	echo "To set up the Apple desktop, run: sudo eclipse-setup-apple-desktop TRANSFER"
	echo "(TRANSFER is the name of your transfer partition)"
}
EOS
}
EOF
plist "$a" > "$W/eclipse-apple-desktop.plist"
mkpkg eclipse-apple-desktop

step "the packages, in $OUT"
for f in "$OUT"/*.pkg; do
	echo "$(pkg query -F "$f" '%n-%v	%sh installed'), $(($(stat -f %z "$f") >> 20)) MB to download"
done
