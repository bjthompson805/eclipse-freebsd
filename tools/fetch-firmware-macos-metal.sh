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
#   macos-system/     this macOS's system, for darwin/setup.sh's Apple root
#   metal-toolchain/  Xcode's Metal compiler, for the Darling root (optional)
#   fetched.txt       what was copied, from which macOS, and when
#
# The macOS and Metal copies are tarballs (FAT keeps no symlinks or
# permissions) in 3.5 GB parts (FAT32's file size limit is 4 GB).
set -u

usage() {
	cat <<'EOF'
Usage: sudo sh fetch-firmware-macos-metal.sh [--firmware] [--macos] [--metal]

Copies what Eclipse FreeBSD needs from this Mac onto the MS-DOS (FAT)
partition this script is on. It only reads macOS and only writes into
that partition: it does not change macOS, create or resize partitions,
install software, or change how the Mac starts up.

  --firmware   Wi-Fi, Bluetooth, trackpad and camera firmware (about 50 MB,
               under a minute). The FreeBSD installer needs this.
  --macos      a copy of this macOS's system (about 15 GB, 15 to 30
               minutes), for running macOS apps in FreeBSD later
               (darwin/setup.sh). Your own files are never copied.
  --metal      Xcode's Metal shader compiler, if Xcode is installed
               (optional, for the same).
  --help       this text.

With no option, it copies all three. Run it again to refresh a copy (after
a macOS update, for instance); each copy replaces the earlier one. To undo
it, delete the folders it made: firmware, macos-system, metal-toolchain.
EOF
}

want_fw= want_macos= want_metal=
for a in "$@"; do
	case $a in
	-h|--help) usage; exit 0 ;;
	--firmware) want_fw=1 ;;
	--macos) want_macos=1 ;;
	--metal) want_metal=1 ;;
	*) echo "Unknown option: $a" >&2; echo >&2; usage >&2; exit 2 ;;
	esac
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

title "Eclipse FreeBSD: copy firmware, macOS and Metal for FreeBSD"
say "This copies files from this Mac (macOS $macos_ver) to:"
say ""
say "    $V   (MS-DOS FAT, $free GB free)"
say ""
say "It only reads macOS and only writes inside that folder. It does not"
say "change macOS, create or resize partitions, install anything, or change"
say "how the Mac starts up. To undo it, delete the folders it makes."
say ""
say "It will copy:"
[ -n "$want_fw" ] &&
    say "  - firmware/         Wi-Fi, Bluetooth, trackpad, camera   about 50 MB"
[ -n "$want_macos" ] &&
    say "  - macos-system/     this macOS's system (no user files)  about 15 GB, 15-30 min"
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
	local D=$V/firmware best= a c bwc3= mt= cam= d f missing=

	title "Firmware -> firmware/"
	say "The Wi-Fi, Bluetooth, trackpad and camera chips run Apple firmware that"
	say "cannot be shared, so it comes from this Mac. Some of it is made for this"
	say "Mac alone (signed for it, or calibrated at the factory)."
	rm -rf "$D"
	mkdir -p "$D" || oops "could not create $D."

	# The Preboot volume's boot set of this macOS (the newest one with
	# the Wi-Fi firmware, if there are several macOS installs).
	for a in /System/Volumes/Preboot/*/boot/active; do
		[ -f "$a" ] || continue
		c=$(dirname "$a")/$(cat "$a")/usr/standalone/firmware
		[ -f "$c/Centauri/ftab.bin" ] || continue
		if [ -z "$best" ] || [ "$c/Centauri/ftab.bin" -nt "$best/Centauri/ftab.bin" ]; then
			best=$c
		fi
	done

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

	for f in /usr/libexec/appleh16camerad /usr/sbin/appleh16camerad; do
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
		echo "macos=$macos_ver"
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
tar_parts() {
	local name=$1 dir=$2 pid
	shift 2
	( tar "$@" 2>> "$dir/tar-errors.txt" | split -b 3500m - "$dir/$name.tar.gz.part-" ) &
	pid=$!
	while kill -0 $pid 2>/dev/null; do
		sleep 5
		[ -t 1 ] && printf '\r  %s: %s copied so far ' "$name" \
		    "$(size "$dir"/$name.tar.gz.part-*)"
	done
	wait $pid
	[ -t 1 ] && printf '\r'
	say "  copied  $name: $(size "$dir"/$name.tar.gz.part-*)                    "
}

# ------------------------------------------------------------------- macOS
fetch_macos() {
	local D=$V/macos-system C=/System/Volumes/Preboot/Cryptexes X

	title "macOS -> macos-system/"
	say "A copy of this macOS's system, from which FreeBSD's Darwin layer makes"
	say "its Apple root, /compat/apple (to run macOS apps). Copied: /System, /usr,"
	say "/bin, /sbin, the OS and App cryptexes, and Safari.app. Not copied: your"
	say "files and settings (/Users, /Library, /private, the Data volume),"
	say "/usr/local and other apps. This takes 15 to 30 minutes."
	mkdir -p "$D" || oops "could not create $D."
	rm -f "$D"/macos.tar.gz.part-* "$D"/cryptexes.tar.gz.part-* \
	    "$D"/safari.tar.gz.part-* "$D/tar-errors.txt"
	sw_vers > "$D/sw_vers.txt" 2>&1
	ls -la /System/Cryptexes "$C" > "$D/cryptexes.txt" 2>&1
	ls -la /Applications/Safari.app > "$D/safari.txt" 2>&1
	echo "System usr bin sbin" > "$D/paths.txt"

	# Left out: the other volumes, /usr/local, and every firmlink macOS
	# lists in /usr/share/firmlinks (Data-volume directories spliced into
	# the system tree). Each pattern is anchored (^): tar matches an
	# exclusion anywhere in a path otherwise.
	X=$D/exclude.txt
	{
		echo '^System/Volumes'
		echo '^usr/local'
		[ -f /usr/share/firmlinks ] && cut -f1 /usr/share/firmlinks | sed 's|^/|^|'
	} > "$X"
	tar_parts macos "$D" -C / -X "$X" -czf - System usr bin sbin
	tar_parts cryptexes "$D" -C "$C" -czf - OS App
	# /Applications is a firmlink (left out above); Safari.app alone
	if [ -e /Applications/Safari.app ] || [ -L /Applications/Safari.app ]; then
		tar_parts safari "$D" -C / -czf - Applications/Safari.app
	fi
	ls -l "$D" > "$D/listing.txt"
	size "$D"/*.tar.gz.part-* > "$D/size.txt"
	if [ -s "$D/tar-errors.txt" ]; then
		say "  A few files could not be read (normal for some protected ones):"
		say "  $D/tar-errors.txt"
	fi
	ls "$D"/macos.tar.gz.part-* > /dev/null 2>&1
}

# ------------------------------------------------------------------- Metal
fetch_metal() {
	local D=$V/metal-toolchain M T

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
	T=$(cd "$(dirname "$M")/../.." && pwd -P)
	echo "$T" > "$D/toolchain-root.txt"
	size "$T" > "$D/toolchain-size.txt"
	otool -L "$M" > "$D/metal-otool-L.txt" 2>&1
	file "$M" > "$D/metal-file.txt" 2>&1
	say "  from $T"
	tar_parts toolchain "$D" -C "$(dirname "$T")" -czf - "$(basename "$T")"
	ls -l "$D" > "$D/listing.txt"
}

[ -n "$want_fw" ] && { fetch_firmware && fw_ok=1; }
[ -n "$want_macos" ] && { fetch_macos && macos_ok=1; }
[ -n "$want_metal" ] && { fetch_metal && metal_ok=1; }

{
	echo "fetched: $(date -u '+%Y-%m-%dT%H:%M:%SZ')"
	echo "macOS: $macos_ver"
	if [ -n "$want_fw" ]; then
		[ -n "$fw_ok" ] && echo "firmware: complete" || echo "firmware: incomplete"
	fi
	if [ -n "$want_macos" ]; then
		[ -n "$macos_ok" ] && echo "macos-system: $(cat "$V/macos-system/size.txt")" ||
		    echo "macos-system: failed"
	fi
	if [ -n "$want_metal" ]; then
		[ -n "$metal_ok" ] &&
		    echo "metal-toolchain: $(cat "$V/metal-toolchain/toolchain-size.txt")" ||
		    echo "metal-toolchain: none"
	fi
} > "$V/fetched.txt"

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
    say "  - In FreeBSD, for macOS apps: sh darwin/setup.sh $(basename "$V")"
[ -z "$want_fw" ] || [ -n "$fw_ok" ]
