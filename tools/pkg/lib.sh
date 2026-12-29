# tools/pkg/lib.sh: what base.sh and darling.sh share (sourced; POSIX sh).
# They set W (the work directory) and OUT (where the packages go).

WWW=https://github.com/bjthompson805/eclipse-freebsd
step() { echo "== $*"; }
die() { echo "$*" >&2; exit 1; }

# mkpkg NAME: the package from $W/NAME.ucl (its manifest), $W/NAME.plist and
# the files in $W/NAME.
mkpkg() {
	pkg create -M "$W/$1.ucl" -p "$W/$1.plist" -r "$W/$1" -o "$OUT"
}

# plist DIR: every file, link and empty directory in DIR, owned by root, with
# the mode it has there (but no set-id bits on files: they would be root's).
plist() {
	(cd "$1" && {
		find . -type f -exec stat -f '@(root,wheel,%Lp) %N' {} +
		find . -type l -exec stat -f '@(root,wheel,) %N' {} +
		find . -mindepth 1 -type d -empty -exec stat -f '@dir(root,wheel,%Mp%Lp) %N' {} +
	}) | sed 's,^\([^ ]*\) \.,\1 ,' | sort -t ' ' -k 2
}

# srcversion PATH...: the time of the last change to these parts of the
# repository, so that a package whose sources are the same keeps its version
# and installed systems do not fetch it again.
srcversion() {
	if [ -z "$(git -C "$ROOT" status --porcelain -- "$@")" ]; then
		TZ=UTC git -C "$ROOT" log -1 --format=%cd --date=format-local:%Y%m%d%H%M -- "$@"
	else
		date -u +%Y%m%d%H%M
	fi
}
