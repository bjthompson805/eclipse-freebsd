#!/bin/sh
# Run in macOS, in Terminal, from the transfer partition (the MS-DOS/FAT
# partition macOS and FreeBSD both read):
#
#   sudo sh /Volumes/<name>/fetch-firmware-macos-metal.sh [--firmware] [--macos] [--metal]
#
# Copies what Eclipse FreeBSD needs from this Mac onto that partition, and
# nothing else. With no option it copies all three; see --help. It only
# reads macOS: no partitions, no installs, no settings, no boot changes.
#
#   firmware/         Wi-Fi, Bluetooth, trackpad and camera firmware sources
#                     (the installer's eclipse-firmware converts them)
#   macos-system/     the stub's macOS system, for the Apple desktop
#                     (eclipse-setup-apple-desktop; optional)
#   metal-toolchain/  Xcode's Metal compiler, for Darling
#                     (eclipse-setup-darling; optional)
#
# The firmware and the macOS system come from the stub ("MacOS Stub", or
# --stub NAME), not from the running macOS: the stub's version is the one
# Eclipse FreeBSD supports (SUPPORTED below, docs/install.md's list), the
# one whose firmware iBoot starts, and the one darwin.ko reports. Its
# volumes are mounted read-only, and unmounted again, to read them.
#
# The macOS and Metal copies are tarballs (FAT keeps no symlinks or
# permissions) in 3.5 GB parts (FAT32's file size limit is 4 GB).
set -u

# The stub's supported macOS versions, as version:build: docs/install.md's
# list (and README.txt's). darwin/apple/mkroot.sh's VERSION and BUILD are
# the one darwin.ko reports, and must be on it.
SUPPORTED="27.2.1:26B131"

usage() {
	cat <<'EOF'
Usage: sudo sh fetch-firmware-macos-metal.sh [--firmware] [--macos] [--metal]
                                             [--stub NAME]

Copies what Eclipse FreeBSD needs from this Mac onto the MS-DOS (FAT)
partition this script is on. It only reads macOS and only writes into
that partition: it does not change macOS, create or resize partitions,
install software, or change how the Mac starts up.

The firmware and the macOS system come from the stub, the macOS install
in "MacOS Stub", which must be a supported version (README.txt). The
script mounts the stub's volumes read-only to read them, and unmounts
them again.

  --firmware   Wi-Fi, Bluetooth, trackpad and camera firmware (about 50 MB,
               under a minute). The FreeBSD installer needs this.
  --macos      a copy of the stub's macOS system (about 15 GB, 15 to 30
               minutes), for the Apple desktop in FreeBSD later
               (optional; needs FreeBSD on ZFS). Your own files are never
               copied.
  --metal      Xcode's Metal shader compiler, if Xcode is installed
               (optional), for macOS games and 3D apps in FreeBSD.
  --stub NAME  the stub's volume name, if it is not "MacOS Stub".
  --help       this text.

With no option, it copies all three. Run it again to refresh a copy; each
copy replaces the earlier one. To undo it, delete the folders it made:
firmware, macos-system, metal-toolchain.
EOF
}

want_fw= want_macos= want_metal= stub_name="MacOS Stub"
while [ $# -gt 0 ]; do
	case $1 in
	-h|--help) usage; exit 0 ;;
	--firmware) want_fw=1 ;;
	--macos) want_macos=1 ;;
	--metal) want_metal=1 ;;
	--stub)
		[ $# -ge 2 ] || { echo "--stub needs a volume name" >&2; exit 2; }
		stub_name=$2
		shift ;;
	*) echo "Unknown option: $1" >&2; echo >&2; usage >&2; exit 2 ;;
	esac
	shift
done
[ -n "$want_fw$want_macos$want_metal" ] || want_fw=1 want_macos=1 want_metal=1

if [ -t 1 ]; then
	B=$(tput bold 2>/dev/null) N=$(tput sgr0 2>/dev/null)
else
	B= N=
fi
say() { printf '%s\n' "$*"; }
title() { printf '\n%s%s%s\n' "$B" "$*" "$N"; }
oops() { printf '\n%sStopped:%s %s\n' "$B" "$N" "$*" >&2; exit 1; }
# The total size of the files or directories (du -c's last line), as 1.2G.
size() { du -csh "$@" 2>/dev/null | awk 'END { print $1 }'; }
# Commands that need the logged-in user's set-up (xcrun finds their Xcode).
asuser() {
	if [ -n "${SUDO_USER:-}" ]; then sudo -u "$SUDO_USER" "$@"; else "$@"; fi
}

# The partition this script is on, which must be FAT: nothing is written
# anywhere else.
V=$(cd "$(dirname "$0")" && pwd -P)
fs=$(mount | awk -v v="$V" 'index($0, " on " v " (") {
    s = $0; sub(/.* \(/, "", s); sub(/[,)].*/, "", s); print s }')
[ "$fs" = msdos ] ||
    oops "this script must be on the MS-DOS (FAT) partition it copies to, at
its top level (it is in $V). Copy it there and run it from there."
[ "$(id -u)" = 0 ] ||
    oops "run it with sudo: some of the files it reads are readable only by
root. It still only reads them.

    sudo sh $0 $*"

free=$(df -k "$V" | awk 'NR == 2 { printf "%.0f", $4 / 1048576 }')
macos_ver="$(sw_vers -productVersion) ($(sw_vers -buildVersion))"

# ------------------------------------------------------------------- stub
# The stub's System and Preboot volumes, mounted read-only where they are
# not mounted already; whatever this script mounts or attaches, it
# unmounts or detaches on the way out.
T=$(mktemp -d /tmp/eclipse-fetch.XXXXXX) || oops "could not make a temporary directory."
mounted= attached=
cleanup() {
	for m in $attached; do hdiutil detach -quiet "$m" || hdiutil detach -quiet -force "$m"; done
	for d in $mounted; do diskutil unmount "$d" > /dev/null 2>&1; done
	# Files and empty mount points only: never rm -r over a mount.
	rm -f "$T"/*.plist
	rmdir "$T"/OS "$T"/App "$T" 2> /dev/null
}
trap cleanup EXIT
trap 'exit 130' INT TERM HUP

pl() { /usr/libexec/PlistBuddy -c "Print :$2" "$1" 2> /dev/null; }

# MP: the mount point of APFS volume $1, mounting it read-only if needed.
mount_ro() {
	diskutil info -plist "$1" > "$T/vol.plist" 2> /dev/null ||
	    oops "diskutil cannot see $1."
	MP=$(pl "$T/vol.plist" MountPoint)
	if [ -z "$MP" ]; then
		diskutil mount readOnly "$1" > /dev/null ||
		    oops "could not mount $1 read-only."
		mounted="$mounted $1"
		diskutil info -plist "$1" > "$T/vol.plist"
		MP=$(pl "$T/vol.plist" MountPoint)
	fi
	[ -n "$MP" ] && [ -d "$MP" ] || oops "$1 has no mount point."
}

# S: the stub's system root ("" when running from the stub); PB: its
# Preboot volume; VG: its volume group's directory there; STUB_DEV and
# STUB_BOOTED.
find_stub() {
	local i=0 j c dev name roles s p ct= sys= pre= names= a n=0

	diskutil apfs list -plist > "$T/apfs.plist" ||
	    oops "diskutil could not list the APFS volumes."
	diskutil info -plist / > "$T/root.plist"
	while c=$(pl "$T/apfs.plist" "Containers:$i:ContainerReference"); do
		j=0 s= p=
		while dev=$(pl "$T/apfs.plist" "Containers:$i:Volumes:$j:DeviceIdentifier"); do
			name=$(pl "$T/apfs.plist" "Containers:$i:Volumes:$j:Name")
			roles=$(pl "$T/apfs.plist" "Containers:$i:Volumes:$j:Roles")
			case $roles in
			*System*)
				names="$names \"$name\""
				[ "$name" = "$stub_name" ] && s=$dev ;;
			*Preboot*) p=$dev ;;
			esac
			j=$((j + 1))
		done
		if [ -n "$s" ]; then
			[ -z "$sys" ] || oops "more than one macOS install is named \"$stub_name\"."
			sys=$s pre=$p ct=$c
		fi
		i=$((i + 1))
	done
	[ -n "$sys" ] || oops "no macOS install named \"$stub_name\" (the stub: README.txt,
step 1). The macOS installs here are:$names. If the stub has another name,
run this again with --stub NAME."
	[ -n "$pre" ] || oops "\"$stub_name\" has no Preboot volume: is macOS installed in it?"
	STUB_DEV=$sys
	if [ "$ct" = "$(pl "$T/root.plist" ParentWholeDisk)" ]; then
		# Running from the stub itself.
		STUB_BOOTED=1 S= PB=/System/Volumes/Preboot
	else
		STUB_BOOTED=
		mount_ro "$sys"; S=$MP
		mount_ro "$pre"; PB=$MP
	fi

	stub_v=$(pl "$S/System/Library/CoreServices/SystemVersion.plist" ProductVersion)
	stub_b=$(pl "$S/System/Library/CoreServices/SystemVersion.plist" ProductBuildVersion)
	stub_ver="$stub_v ($stub_b)"
	case " $SUPPORTED " in
	*" $stub_v:$stub_b "*) ;;
	*) oops "\"$stub_name\" has macOS $stub_ver, which Eclipse FreeBSD does not
support. Supported: $(echo "$SUPPORTED" | sed 's/:\([^ ]*\)/ (\1)/g').
Install a supported one into it as README.txt's step 1 says." ;;
	esac

	# Its volume group's boot files: one group in the stub's container.
	VG=
	for a in "$PB"/*/boot/active; do
		[ -f "$a" ] || continue
		VG=${a%/boot/active} n=$((n + 1))
	done
	[ "$n" = 1 ] || oops "found $n macOS boot sets in $PB, not one; cannot tell
which is the stub's."
}

if [ -n "$want_fw$want_macos" ]; then
	find_stub
	src_say="the stub, \"$stub_name\" (macOS $stub_ver)"
else
	stub_ver=
	src_say="this macOS ($macos_ver)"
fi

title "Eclipse FreeBSD: copy firmware, macOS and Metal for FreeBSD"
say "This copies files from $src_say to:"
say ""
say "    $V   (MS-DOS FAT, $free GB free)"
say ""
say "It only reads macOS and only writes inside that folder. It does not"
say "change macOS, create or resize partitions, install anything, or change"
say "how the Mac starts up. To undo it, delete the folders it makes."
[ -n "$mounted" ] &&
    say "To read the stub it mounted its volumes read-only; it unmounts them at the end."
say ""
say "It will copy:"
[ -n "$want_fw" ] &&
    say "  - firmware/         Wi-Fi, Bluetooth, trackpad, camera   about 50 MB"
[ -n "$want_macos" ] &&
    say "  - macos-system/     the stub's system (no user files)    about 15 GB, 15-30 min"
[ -n "$want_metal" ] &&
    say "  - metal-toolchain/  Xcode's Metal compiler (if present)  about 1 GB"
if [ -n "$want_macos" ] && [ "$free" -lt 16 ] && [ ! -d "$V/macos-system" ]; then
	oops "the macOS copy needs about 16 GB free on $V; it has $free GB."
fi
if [ -t 0 ]; then
	say ""
	printf 'Press Return to start, or Control-C to stop. '
	read -r _
fi

fw_ok= macos_ok= metal_ok=

# ---------------------------------------------------------------- firmware
fetch_firmware() {
	local D=$V/firmware best= bwc3= mt= cam= d f missing=

	title "Firmware -> firmware/"
	say "The Wi-Fi, Bluetooth, trackpad and camera chips run Apple firmware that"
	say "cannot be shared, so it comes from this Mac. Some of it is made for this"
	say "Mac alone (signed for it, or calibrated at the factory)."
	rm -rf "$D"
	mkdir -p "$D" || oops "could not create $D."

	# The stub's boot set in its Preboot volume: the firmware of the
	# macOS version Eclipse FreeBSD supports.
	best=$VG/boot/$(cat "$VG/boot/active")/usr/standalone/firmware
	[ -f "$best/Centauri/ftab.bin" ] || best=

	if [ -n "$best" ]; then
		cp -R "$best/Centauri" "$D/Centauri" &&
		    say "  copied  Wi-Fi/Bluetooth firmware  $(size "$D/Centauri")  from $best/Centauri"
		mt=$(find "$best" -iname '*multitouch*' -type f 2>/dev/null | head -1)
	else
		missing="$missing Wi-Fi/Bluetooth,"
	fi
	if [ -n "$mt" ]; then
		cp "$mt" "$D/multitouch.img4" &&
		    say "  copied  trackpad firmware         $(size "$D/multitouch.img4")  from $mt"
	else
		say "  (no trackpad firmware in the Preboot volume: FreeBSD will download"
		say "   it from Apple once it is online)"
	fi

	for d in /System/Volumes/Hardware /System/Volumes/Preboot /private/var; do
		[ -d "$d" ] || continue
		bwc3=$(find "$d" -name 'BWC3-*' -type f 2>/dev/null | head -1)
		[ -n "$bwc3" ] && break
	done
	if [ -n "$bwc3" ]; then
		cp "$bwc3" "$D/" &&
		    say "  copied  Wi-Fi radio calibration   $(size "$D/$(basename "$bwc3")")  from $bwc3"
	else
		missing="$missing Wi-Fi calibration,"
	fi

	for f in "$S"/usr/libexec/appleh16camerad "$S"/usr/sbin/appleh16camerad; do
		[ -f "$f" ] && { cam=$f; break; }
	done
	if [ -n "$cam" ]; then
		cp "$cam" "$D/" &&
		    say "  copied  camera tuning (in $(basename "$cam"))  $(size "$D/appleh16camerad")  from $cam"
	else
		missing="$missing camera tuning,"
	fi

	{
		echo "model=$(sysctl -n hw.model)"
		echo "macos=$stub_ver"
		echo "stub=$stub_name"
		echo "running=$macos_ver"
		echo "copied=$(date -u '+%Y-%m-%dT%H:%M:%SZ')"
	} > "$D/info.txt"
	if [ -n "$missing" ]; then
		say "  Not found:${missing%,}. FreeBSD runs without them, but those parts"
		say "  will not work."
		return 1
	fi
	return 0
}

# One tar stream into 3.5 GB parts, with the amount copied shown as it goes.
# What tar could not read is shown once it is done, and kept in
# $dir/tar-errors.txt, which exists only when something failed.
tar_parts() {
	local name=$1 dir=$2 pid err=$T/tar-errors-$1.txt
	shift 2
	( tar "$@" 2> "$err" | split -b 3500m - "$dir/$name.tar.gz.part-" ) &
	pid=$!
	while kill -0 $pid 2>/dev/null; do
		sleep 5
		[ -t 1 ] && printf '\r  %s: %s copied so far ' "$name" \
		    "$(size "$dir"/$name.tar.gz.part-*)"
	done
	wait $pid
	[ -t 1 ] && printf '\r'
	say "  copied  $name: $(size "$dir"/$name.tar.gz.part-*)                    "
	if [ -s "$err" ]; then
		say "  $name: tar could not read these:"
		sed 's/^/    /' "$err"
		cat "$err" >> "$dir/tar-errors.txt"
	fi
	rm -f "$err"
}

# ------------------------------------------------------------------- macOS
fetch_macos() {
	local D=$V/macos-system C=/System/Volumes/Preboot/Cryptexes X R=${S:-/} cx= img k

	title "macOS -> macos-system/"
	say "A copy of the stub's macOS system, from which FreeBSD's Darwin layer"
	say "makes its Apple root, /compat/apple (to run macOS apps). Copied: /System,"
	say "/usr, /bin, /sbin, the OS and App cryptexes, and the Safari.app link."
	say "Not copied: your files and settings (/Users, /Library, /private, the"
	say "Data volume), /usr/local and other apps. This takes 15 to 30 minutes."

	# A volume mounted with its owners ignored reads every file as one
	# user's: the copy would lose root's and the system's ownership.
	if [ -z "$STUB_BOOTED" ]; then
		diskutil info -plist "$STUB_DEV" > "$T/vol.plist"
		if [ "$(pl "$T/vol.plist" GlobalPermissionsEnabled)" = false ]; then
			say "  The stub's system volume is mounted with its owners ignored, so a"
			say "  copy would lose the files' owners. Not copied."
			return 1
		fi
	fi

	# The stub's OS and App cryptexes: disk images in its Preboot volume,
	# attached read-only at $T/OS and $T/App (the names the tarball keeps).
	if [ -z "$STUB_BOOTED" ]; then
		C=$T
		for k in OS App; do
			img=$(ls "$VG"/cryptex1/current/"$(echo $k | tr A-Z a-z)"*.dmg 2> /dev/null | head -1)
			mkdir -p "$T/$k"
			if [ -n "$img" ] && hdiutil attach -readonly -nobrowse -noverify \
			    -noautoopen -mountpoint "$T/$k" "$img" > /dev/null 2>&1 &&
			    [ -d "$T/$k/System" ]; then
				attached="$T/$k $attached"
				cx="$cx $img"
			else
				C=
			fi
		done
		if [ -z "$C" ] && [ "$stub_ver" = "$macos_ver" ]; then
			# The same build: the running system's cryptexes are the stub's.
			say "  (the stub's cryptex images did not open; this macOS is the same"
			say "   build, so its cryptexes are copied instead)"
			C=/System/Volumes/Preboot/Cryptexes cx=
		elif [ -z "$C" ]; then
			say "  The stub's cryptex images ($VG/cryptex1/current) did not open,"
			say "  and this macOS is a different build ($macos_ver), so its own cannot"
			say "  stand in. Not copied. In that directory:"
			ls -la "$VG/cryptex1/current" 2>&1 | sed 's/^/    /'
			return 1
		fi
	fi

	mkdir -p "$D" || oops "could not create $D."
	rm -f "$D"/macos.tar.gz.part-* "$D"/cryptexes.tar.gz.part-* \
	    "$D"/safari.tar.gz.part-* "$D/tar-errors.txt"
	# sw_vers's format, of the stub (darwin/apple/mkroot.sh checks it)
	printf 'ProductName:\t\t%s\nProductVersion:\t\t%s\nBuildVersion:\t\t%s\n' \
	    "$(pl "$R/System/Library/CoreServices/SystemVersion.plist" ProductName)" \
	    "$stub_v" "$stub_b" > "$D/sw_vers.txt"
	{
		echo "stub: \"$stub_name\" ($STUB_DEV) at $R"
		echo "cryptexes from: $C${cx:+ (images:$cx)}"
		ls -la "$C"
	} > "$D/cryptexes.txt" 2>&1
	ls -la /Applications/Safari.app > "$D/safari.txt" 2>&1
	echo "System usr bin sbin" > "$D/paths.txt"

	# Left out: the other volumes, /usr/local, and every firmlink macOS
	# lists in usr/share/firmlinks (Data-volume directories spliced into
	# the system tree). Each pattern is anchored (^): tar matches an
	# exclusion anywhere in a path otherwise.
	X=$D/exclude.txt
	{
		echo '^System/Volumes'
		echo '^usr/local'
		[ -f "$R/usr/share/firmlinks" ] &&
		    cut -f1 "$R/usr/share/firmlinks" | sed 's|^/|^|'
	} > "$X"
	tar_parts macos "$D" -C "$R" -X "$X" -czf - System usr bin sbin
	tar_parts cryptexes "$D" -C "$C" -czf - OS App
	# /Applications is a firmlink (left out above), on the Data volume, and
	# Safari.app in it is a link into the App cryptex; the stub's Data
	# volume stays shut, so the link comes from this macOS (the same link
	# on every macOS with an App cryptex).
	if [ -e /Applications/Safari.app ] || [ -L /Applications/Safari.app ]; then
		tar_parts safari "$D" -C / -czf - Applications/Safari.app
	fi
	ls -l "$D" > "$D/listing.txt"
	size "$D"/*.tar.gz.part-* > "$D/size.txt"
	if [ -f "$D/tar-errors.txt" ]; then
		say "  Some files could not be read (listed above; normal for a few"
		say "  protected ones). The list is also in $D/tar-errors.txt."
	fi
	ls "$D"/macos.tar.gz.part-* > /dev/null 2>&1
}

# ------------------------------------------------------------------- Metal
fetch_metal() {
	local D=$V/metal-toolchain M TC

	title "Metal compiler -> metal-toolchain/"
	say "Xcode's Metal shader compiler, which the Darling root runs for programs"
	say "that compile shaders from source. Optional: it needs Xcode (or its Metal"
	say "Toolchain download)."
	M=$(asuser xcrun --find metal 2>/dev/null)
	if [ -z "$M" ] || [ ! -x "$M" ]; then
		say "  No Metal compiler found, so none was copied. If Xcode is installed,"
		say "  the compiler may be a separate download:"
		say "      xcodebuild -downloadComponent MetalToolchain"
		say "  then run this again with --metal."
		return 1
	fi
	mkdir -p "$D" || oops "could not create $D."
	rm -f "$D"/toolchain.tar.gz.part-* "$D/tar-errors.txt"
	sw_vers > "$D/sw_vers.txt" 2>&1
	asuser xcode-select -p > "$D/xcode-select.txt" 2>&1
	asuser xcodebuild -version > "$D/xcodebuild-version.txt" 2>&1
	echo "$M" > "$D/metal-path.txt"
	asuser xcrun --find metallib > "$D/metallib-path.txt" 2>&1
	asuser xcrun metal --version > "$D/metal-version.txt" 2>&1
	# The toolchain root (.../<name>.xctoolchain) is three levels above
	# usr/bin/metal.
	TC=$(cd "$(dirname "$M")/../.." && pwd -P)
	echo "$TC" > "$D/toolchain-root.txt"
	size "$TC" > "$D/toolchain-size.txt"
	otool -L "$M" > "$D/metal-otool-L.txt" 2>&1
	file "$M" > "$D/metal-file.txt" 2>&1
	say "  from $TC"
	tar_parts toolchain "$D" -C "$(dirname "$TC")" -czf - "$(basename "$TC")"
	[ -f "$D/tar-errors.txt" ] &&
	    say "  The files tar could not read (above) are also in $D/tar-errors.txt."
	ls -l "$D" > "$D/listing.txt"
}

[ -n "$want_fw" ] && { fetch_firmware && fw_ok=1; }
[ -n "$want_macos" ] && { fetch_macos && macos_ok=1; }
[ -n "$want_metal" ] && { fetch_metal && metal_ok=1; }

title "Done"
say "On $V now:"
for d in firmware macos-system metal-toolchain; do
	[ -d "$V/$d" ] && say "  $d/  $(size "$V/$d")"
done
say "Nothing outside $V was changed."
say ""
say "Next:"
[ -n "$want_fw" ] &&
    say "  - Install eclipse-boot.bin from Recovery and run the installer (README.txt)."
[ -n "$want_macos" ] && [ -n "$macos_ok" ] &&
    say "  - In FreeBSD, for the Apple desktop: sudo eclipse-setup-apple-desktop $(basename "$V")"
[ -n "$want_metal" ] && [ -n "$metal_ok" ] &&
    say "  - In FreeBSD, for macOS apps in Darling: sudo eclipse-setup-darling $(basename "$V")"
[ -z "$want_fw" ] || [ -n "$fw_ok" ]
