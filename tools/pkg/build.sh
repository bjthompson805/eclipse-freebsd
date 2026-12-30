#!/bin/sh
# Build Eclipse FreeBSD's package repository: the ports this system patches
# (freebsd/ports: libdrm, libinput, Mesa, aquamarine, Hyprland) and its own
# (libva-v4l2_request, the video decoder's VA-API driver), built by
# poudriere in a clean FreeBSD 15.1 jail against the ports tree FreeBSD's
# packages (quarterly or latest: BRANCH) come from, with every other
# dependency taken from those packages. Installed systems get them from the
# GitHub release publish.sh uploads to (system/pkg/eclipse.conf).
#
# Usage (on the Mac, as a user with sudo): sh tools/pkg/build.sh [bulk options]
#   bulk options go to poudriere bulk: -n shows what it would build and
#   fetch and stops there, -v explains its fetch decisions.
# Writes the signed repository to $OBJ/pkg/repo, with the base system's
# packages (the kernel...), which tools/pkg/base.sh makes first, and the
# Darwin layer's (tools/pkg/darling.sh, first too). The ports are built from
# the tracked files of the working tree (uncommitted changes included).
#
# The signing key is $ECLIPSE_PKG_KEY (default
# ~/.config/eclipse-freebsd/pkg.key); its public half is
# system/pkg/eclipse.pub. Make a new pair with
#   openssl genrsa -out ~/.config/eclipse-freebsd/pkg.key 4096
#   openssl rsa -in ~/.config/eclipse-freebsd/pkg.key -pubout > system/pkg/eclipse.pub
# (every installed system then needs the new eclipse.pub).
set -eu
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
. "$ROOT/tools/env.sh"
P=$OBJ/pkg
REL=${FREEBSD_RELEASE:-15.1-RELEASE}
JAIL=e$(echo "$REL" | sed 's/-RELEASE//; s/\.//')	# e151
# BRANCH: the FreeBSD packages to build against, quarterly (the default, as
# a FreeBSD install has; the current quarter's ports branch, e.g. 2026Q4) or
# latest (the ports tree's main). The packages work only with that branch.
BRANCH=${BRANCH:-quarterly}
case $BRANCH in
quarterly)
	PBRANCH=$(date -u +%Y)Q$(( ($(date -u +%m | sed 's/^0//') + 2) / 3 ))
	PTREE=q$PBRANCH ;;
latest)	PBRANCH=main PTREE=main ;;
*)	echo "BRANCH is quarterly or latest" >&2; exit 2 ;;
esac
KEY=${ECLIPSE_PKG_KEY:-$HOME/.config/eclipse-freebsd/pkg.key}
ALL_ORIGINS="graphics/libdrm x11/libinput graphics/mesa-libs graphics/mesa-dri
    multimedia/libva-v4l2_request x11-toolkits/aquamarine x11-wm/hyprland"
# ORIGINS (default: all of them) builds only some, to test; the repository
# is made only from a build of all.
ORIGINS=${ORIGINS:-$ALL_ORIGINS}
ECLIPSE_PKG_NAMES="libdrm libinput mesa-libs mesa-dri libva-v4l2_request aquamarine hyprland"
BASE_PKG_NAMES="eclipse-kernel eclipse-system speakersafetyd FreeBSD-powerd FreeBSD-bluetooth"
DARWIN_PKG_NAMES="eclipse-darling eclipse-apple-desktop"
step() { echo "== $*"; }
for n in $DARWIN_PKG_NAMES; do
	[ "$(ls "$P/darling/$n"-[0-9]*.pkg 2>/dev/null | wc -l)" -eq 1 ] ||
	    { echo "no $n package in $P/darling: run tools/pkg/darling.sh first" >&2; exit 1; }
done
for n in $BASE_PKG_NAMES; do
	[ "$(ls "$P/base/$n"-[0-9]*.pkg 2>/dev/null | wc -l)" -eq 1 ] ||
	    { echo "no $n package in $P/base: run tools/pkg/base.sh first" >&2; exit 1; }
done

[ "$(uname -p)" = aarch64 ] || { echo "run this on the Mac (FreeBSD/arm64)" >&2; exit 1; }
[ -f "$KEY" ] || { echo "no signing key at $KEY (see the top of $0)" >&2; exit 1; }
openssl rsa -in "$KEY" -pubout 2>/dev/null | cmp -s - "$ROOT/system/pkg/eclipse.pub" ||
    { echo "$KEY is not the key of system/pkg/eclipse.pub" >&2; exit 1; }
command -v poudriere > /dev/null || sudo pkg install -y poudriere
command -v jq > /dev/null || sudo pkg install -y jq

# Two configurations sharing poudriere.d (the jail and the ports trees): etc
# never fetches our packages' names, etc-deps (the first bulk pass) does.
mkdir -p "$P/etc/poudriere.d" "$P/etc-deps" "$P/distfiles/eclipse"
ln -sfn ../etc/poudriere.d "$P/etc-deps/poudriere.d"
{
	cat "$ROOT/tools/pkg/poudriere.conf"
	echo "DISTFILES_CACHE=$P/distfiles"
} > "$P/etc-deps/poudriere.conf"
{
	cat "$P/etc-deps/poudriere.conf"
	echo "PACKAGE_FETCH_BLACKLIST=\"$ECLIPSE_PKG_NAMES\""
} > "$P/etc/poudriere.conf"
pq() { sudo poudriere -e "$P/etc" "$@"; }
pqdeps() { sudo poudriere -e "$P/etc-deps" "$@"; }

step "the jail ($REL) and the $PBRANCH ports tree"
pq jail -l -n -q | grep -qx "$JAIL" ||
	pq jail -c -j "$JAIL" -v "$REL" -a arm64.aarch64 -m "tar=$DL/freebsd-$REL/base.txz"
pq ports -l -n -q | grep -qx "$PTREE" ||
	pq ports -c -p "$PTREE" -m git+https -B "$PBRANCH"
# FreeBSD builds its packages every few days from a snapshot of the branch,
# and every package records the ports commit it was built from. The tree
# goes to the commit of the newest build: one any newer would make poudriere
# rebuild what changed since (LLVM, Python...) and link ours against
# versions the repository does not have.
site=$P/packagesite-$BRANCH.pkg
fetch -q -o "$site" "https://pkg.FreeBSD.org/FreeBSD:15:aarch64/$BRANCH/packagesite.pkg"
commit=$(tar -xOf "$site" packagesite.yaml |
    jq -r '.annotations | select(.ports_top_git_hash) | "\(.build_timestamp) \(.ports_top_git_hash)"' |
    sort | tail -1 | cut -d' ' -f2)
[ -n "$commit" ] || { echo "no ports commit in the $BRANCH packagesite" >&2; exit 1; }
PT=$(pq ports -l -q | awk -v p="$PTREE" '$1 == p { print $NF }')
sudo git -C "$PT" -c safe.directory='*' fetch -q --depth 1 origin "$commit"
sudo git -C "$PT" -c safe.directory='*' checkout -q --detach "$commit"
echo "ports tree at $commit, the $BRANCH packages' build"

step "the overlay: freebsd/ports and the Mesa distfile"
# The tracked files of the working tree, as a commit (HEAD if unchanged).
rev=$(git -C "$ROOT" stash create)
rev=${rev:-HEAD}
O=$P/overlay
rm -rf "$O"
mkdir -p "$O"
git -C "$ROOT" archive "$rev" freebsd/ports | tar -xf - -C "$O" --strip-components 2
rm -f "$O/build.sh"
# The kernel's V4L2 headers, for the video decoder's driver.
v4l2=sys/arm64/apple/v4l2
mkdir -p "$O/multimedia/libva-v4l2_request/files/include/${v4l2#sys/}"
cp "$SRC/$v4l2"/*.h "$O/multimedia/libva-v4l2_request/files/include/${v4l2#sys/}/"
# The Mesa version: VERSION, then the time of its last change.
if git -C "$ROOT" diff --quiet HEAD -- graphics/mesa; then
	when=$(git -C "$ROOT" log -1 --format=%cd --date=format-local:%Y%m%d%H%M -- graphics/mesa)
else
	when=$(date -u +%Y%m%d%H%M)
fi
mver=$(sed 's/-.*//' "$MESA/VERSION").$when
mname=mesa-eclipse-$mver
mdist=$P/distfiles/eclipse/$mname.tar.xz
if [ ! -f "$mdist" ]; then
	git -C "$ROOT" archive --prefix="$mname/" "$rev:graphics/mesa" | xz -T0 > "$mdist.part"
	mv "$mdist.part" "$mdist"
fi
printf 'MESAVERSION=\t%s\nMESA_DISTNAME=\t%s\n' "$mver" "$mname" \
    > "$O/graphics/mesa-dri/Makefile.version"
{
	echo "TIMESTAMP = $(date +%s)"
	echo "SHA256 (eclipse/$mname.tar.xz) = $(sha256 -q "$mdist")"
	echo "SIZE (eclipse/$mname.tar.xz) = $(stat -f %z "$mdist")"
} > "$O/graphics/mesa-dri/distinfo"
cp "$O/graphics/mesa-dri/distinfo" "$O/graphics/mesa-libs/distinfo"
pq ports -l -n -q | grep -qx eclipse || pq ports -c -p eclipse -m null -M "$O"

step "poudriere bulk (Mesa $mver)"
# Two passes. FreeBSD's packages that depend on ours (cairo on Mesa, ffmpeg
# on libdrm...) record the versions they were built with, ours have other
# versions, and poudriere would rebuild all of those, then everything that
# depends on them. So first FreeBSD's own versions of the same ports, which
# fetches every dependency and builds nothing; then ours, with -S, which
# keeps those packages as they are. Our packages link against the same
# libraries (sonames) as FreeBSD's.
# OURS_ONLY=1 skips the first pass, to retry ours after a failure.
# FreeBSD has no libva-v4l2_request: what it needs instead.
theirs=$(echo $ORIGINS | sed 's,multimedia/libva-v4l2_request,multimedia/libva,')
[ -n "${OURS_ONLY:-}" ] || pqdeps bulk -j "$JAIL" -p "$PTREE" -b "$BRANCH" "$@" $theirs
# aquamarine and Hyprland after the others: with -S poudriere does not know
# that FreeBSD's packages they need depend on our Mesa, and would install
# them before our Mesa is built.
last="x11-toolkits/aquamarine x11-wm/hyprland"
first= later=
for o in $ORIGINS; do
	case " $last " in *" $o "*) later="$later $o" ;; *) first="$first $o" ;; esac
done
[ -z "$first" ] || pq bulk -j "$JAIL" -p "$PTREE" -O eclipse -b "$BRANCH" -S "$@" $first
[ -z "$later" ] || pq bulk -j "$JAIL" -p "$PTREE" -O eclipse -b "$BRANCH" -S "$@" $later
case " $* " in *" -n "*) exit 0 ;; esac
[ "$ORIGINS" = "$ALL_ORIGINS" ] || exit 0

step "the repository"
ALL=/usr/local/poudriere/data/packages/$JAIL-$PTREE/All
R=$P/repo
rm -rf "$R"
mkdir -p "$R"
# One file per package, named without its version: GitHub renames release
# assets with characters such as "," in them (libdrm-2.4.134_1,1.pkg).
for f in "$ALL"/*.pkg; do
	n=$(pkg query -F "$f" '%n')
	case " $ECLIPSE_PKG_NAMES " in *" $n "*) cp "$f" "$R/$n.pkg" ;; esac
done
for n in $ECLIPSE_PKG_NAMES; do
	[ -f "$R/$n.pkg" ] || { echo "no $n package in $ALL" >&2; exit 1; }
done
# The base system's packages, one of each (tools/pkg/base.sh).
for n in $BASE_PKG_NAMES; do
	cp "$P/base/$n"-[0-9]*.pkg "$R/$n.pkg"
done
for n in $DARWIN_PKG_NAMES; do
	cp "$P/darling/$n"-[0-9]*.pkg "$R/$n.pkg"
done
pkg repo "$R" "$KEY"
for n in $ECLIPSE_PKG_NAMES $BASE_PKG_NAMES $DARWIN_PKG_NAMES; do
	pkg query -F "$R/$n.pkg" '%n-%v'
done
ls -l "$R"
