# darwin/transfer.sh: the transfer partition, the FAT32 partition macOS and
# FreeBSD both mount, for the Darwin installers (sourced; POSIX sh).
#
# The transfer partition is the only per-machine input of the install: its
# Mac's macOS (macos-system/, the Apple root) and Metal compiler
# (metal-toolchain/, optional), written in macOS by prepare-transfer.sh.
# The installers take it as a mounted directory, a device
# (/dev/diskid/...p5, /dev/nda0p5) or its FAT volume label, and mount it
# read-only when they need to.
#
#   transfer_open ARG    sets TRANSFER (a directory with its files),
#                        mounting it read-only first if it isn't mounted
#   transfer_close       unmounts it if transfer_open mounted it
#   transfer_prepared    true if TRANSFER holds a prepared macos-system/
#   transfer_has_metal   true if it holds a Metal toolchain
#   transfer_put_scripts copies the macOS-side scripts onto it (read-write,
#                        briefly) and says what to run in macOS
#
# Needs root (or sudo) to read devices and mount. $DARWIN_DIR is the
# repository's darwin/ directory.

if [ "$(id -u)" = 0 ]; then _tr_su=; else _tr_su=sudo; fi
_tr_dev=
_tr_mnt=	# set when transfer_open mounted it

# The device for ARG: itself, or the partition whose FAT label is ARG.
_tr_device() {
	case $1 in
	/dev/*) echo "$1"; return 0 ;;
	esac
	for d in /dev/diskid/*p[0-9]* /dev/nda*p[0-9]* /dev/ada*p[0-9]* \
	    /dev/da*p[0-9]* /dev/msdosfs/*; do
		[ -c "$d" ] || continue
		if $_tr_su fstyp -l "$d" 2>/dev/null | grep -qx "msdosfs $1"; then
			echo "$d"
			return 0
		fi
	done
	return 1
}

# Where DEV is mounted already, if it is.
_tr_mounted() {
	mount -p | awk -v d="$1" '$1 == d { print $2; exit }'
}

transfer_open() {
	if [ -d "$1" ]; then
		TRANSFER=$(cd "$1" && pwd)
		return 0
	fi
	_tr_dev=$(_tr_device "$1") ||
	    { echo "transfer partition: no FAT partition $1 (give its device or label)" >&2
	      return 1; }
	TRANSFER=$(_tr_mounted "$_tr_dev")
	[ -n "$TRANSFER" ] && return 0
	_tr_mnt=$(mktemp -d -t transfer) &&
	    $_tr_su mount -t msdosfs -o ro "$_tr_dev" "$_tr_mnt" ||
	    { echo "transfer partition: can't mount $_tr_dev" >&2; return 1; }
	TRANSFER=$_tr_mnt
}

transfer_close() {
	if [ -n "$_tr_mnt" ]; then
		$_tr_su umount "$_tr_mnt" 2>/dev/null
		rmdir "$_tr_mnt" 2>/dev/null
		_tr_mnt=
	fi
}

transfer_prepared() {
	[ -f "$TRANSFER/macos-system/sw_vers.txt" ] &&
	    ls "$TRANSFER"/macos-system/macos.tar.gz.part-* > /dev/null 2>&1 &&
	    ls "$TRANSFER"/macos-system/cryptexes.tar.gz.part-* > /dev/null 2>&1
}

transfer_has_metal() {
	ls "$TRANSFER"/metal-toolchain/toolchain.tar.gz.part-* > /dev/null 2>&1
}

# The macOS-side scripts onto the transfer partition, so the Mac needs
# nothing else.
transfer_put_scripts() {
	local dir=$TRANSFER rw=
	if [ -n "$_tr_mnt" ]; then
		# ours, read-only: read-write for the copy
		$_tr_su umount "$_tr_mnt" &&
		    $_tr_su mount -t msdosfs "$_tr_dev" "$_tr_mnt" || return 1
		rw=1
	fi
	$_tr_su cp "$DARWIN_DIR/prepare-transfer.sh" \
	    "$DARWIN_DIR/apple/fetch-macos.sh" \
	    "$DARWIN_DIR/metal/fetch-metal-toolchain.sh" "$dir/" || return 1
	if [ -n "$rw" ]; then
		$_tr_su umount "$_tr_mnt" &&
		    $_tr_su mount -t msdosfs -o ro "$_tr_dev" "$_tr_mnt"
	fi
	cat <<EOF
The transfer partition isn't prepared yet. Its preparation script is on it
now: start macOS, and in Terminal run

    sudo sh /Volumes/<its name>/prepare-transfer.sh

(it copies this Mac's macOS and, if Xcode has it, the Metal compiler; about
15 GB), then come back to FreeBSD and run this again.
EOF
}
