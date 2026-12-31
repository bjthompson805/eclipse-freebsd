# darwin/transfer.sh: the transfer partition, the FAT32 partition macOS and
# FreeBSD both mount, for the Darwin installers (sourced; POSIX sh).
#
# The transfer partition is the only per-machine input of the install: its
# Mac's macOS (macos-system/, the Apple root) and Metal compiler
# (metal-toolchain/, optional), written in macOS by
# tools/fetch-firmware-macos-metal.sh.
# The installers take it as a mounted directory, a device
# (/dev/diskid/...p5, /dev/nda0p5) or its FAT volume label, and mount it
# read-only when they need to.
#
#   transfer_open ARG    sets TRANSFER (a directory with its files),
#                        mounting it read-only first if it isn't mounted
#   transfer_close       unmounts it if transfer_open mounted it
#   transfer_prepared    true if TRANSFER holds a prepared macos-system/
#   transfer_has_metal   true if it holds a Metal toolchain
#   transfer_install_metal ROOT  puts that toolchain into the Darling root
#   transfer_put_scripts [OPTIONS]  copies the macOS-side script onto it
#                        (read-write, briefly) and says what to run in macOS,
#                        with OPTIONS (default: --macos --metal)
#   transfer_labels      the FAT partitions' names, for a person to pick from
#
# Needs root (or sudo) to read devices and mount. $DARWIN_DIR is the
# repository's darwin/ directory, or /usr/local/libexec/darwin on installed
# systems (the eclipse-system package).

if [ "$(id -u)" = 0 ]; then _tr_su=; else _tr_su=sudo; fi
_tr_dev=
_tr_mnt=	# set when transfer_open mounted it

transfer_labels() {
	local d
	for d in /dev/diskid/*p[0-9]* /dev/nda*p[0-9]* /dev/ada*p[0-9]* \
	    /dev/da*p[0-9]* /dev/msdosfs/*; do
		[ -c "$d" ] || continue
		$_tr_su fstyp -l "$d" 2>/dev/null | sed -n 's/^msdosfs //p'
	done | grep -vx 'EFI.*' | sort -u
}

# The device for ARG: itself, or the partition whose FAT label is ARG (in
# either case: FAT labels are capitals, whatever was typed to make them).
_tr_device() {
	local d
	case $1 in
	/dev/*) echo "$1"; return 0 ;;
	esac
	for d in /dev/diskid/*p[0-9]* /dev/nda*p[0-9]* /dev/ada*p[0-9]* \
	    /dev/da*p[0-9]* /dev/msdosfs/*; do
		[ -c "$d" ] || continue
		if $_tr_su fstyp -l "$d" 2>/dev/null | grep -qixF "msdosfs $1"; then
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

# Apple's Metal compiler, which -newLibraryWithSource: runs, where Darling's
# Metal.framework (MTLDevice.mm) looks for it. macOS's own metadata stays
# behind, as in the Apple root (mkroot.sh).
transfer_install_metal() {
	local t=$1/Library/Developer/Toolchains
	mkdir -p "$t" &&
	    cat "$TRANSFER"/metal-toolchain/toolchain.tar.gz.part-* |
	    tar -xzpf - -C "$t" --no-fflags --no-xattrs --exclude '._*'
}

# The macOS-side script onto the transfer partition, so the Mac needs
# nothing else.
transfer_put_scripts() {
	local dir=$TRANSFER rw= opts="${*:---macos --metal}" what name metal yes
	local script=$DARWIN_DIR/fetch-firmware-macos-metal.sh
	[ -f "$script" ] || script=$DARWIN_DIR/../tools/fetch-firmware-macos-metal.sh
	if [ -n "$_tr_mnt" ]; then
		# ours, read-only: read-write for the copy
		$_tr_su umount "$_tr_mnt" &&
		    $_tr_su mount -t msdosfs "$_tr_dev" "$_tr_mnt" || return 1
		rw=1
	fi
	$_tr_su cp "$script" "$dir/fetch-firmware-macos-metal.sh" || return 1
	if [ -n "$rw" ]; then
		$_tr_su umount "$_tr_mnt" &&
		    $_tr_su mount -t msdosfs -o ro "$_tr_dev" "$_tr_mnt"
	fi
	name=
	[ -z "$_tr_dev" ] || name=$($_tr_su fstyp -l "$_tr_dev" 2>/dev/null | sed -n 's/^msdosfs //p')
	case $opts in
	*--macos*--metal*) what="a copy of this Mac's macOS (about 15 GB) and, if you
want it, Apple's Metal compiler, from Xcode" ;;
	*--macos*) what="a copy of this Mac's macOS (about 15 GB)" ;;
	*) what="Apple's Metal compiler, from Xcode" ;;
	esac
	case $opts in
	*--macos*--metal*) yes="macOS's system and the Metal compiler" ;;
	*--macos*) yes="macOS's system" ;;
	*) yes="the Metal compiler" ;;
	esac
	case $opts in
	*--metal*) metal="
     It takes the Metal compiler from one version of Xcode; if you don't
     have that one, it says how to install it." ;;
	*) metal= ;;
	esac
	cat <<EOF
The transfer partition needs $what.
The script that makes the copy is on the partition now:

  1. Restart into macOS: hold the power button as the Mac starts, and pick
     macOS.
  2. In macOS, open Terminal and run:

       sudo sh /Volumes/${name:-<its name>}/fetch-firmware-macos-metal.sh

     It asks before each copy: say yes to $yes.$metal

  3. Restart into FreeBSD and run this again.
EOF
}
