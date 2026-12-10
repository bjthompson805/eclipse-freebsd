#!/bin/sh
# Build the small RAM root for the USB0 translated-DART regression.
# Usage: mk-ssd-read-mfs.sh /path/to/mfsroot.gz [installworld directory]
set -eu
output=${1:?supply the output mfsroot.gz path}
fb=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
world=${2:-$fb/../obj/world4k}
scratch=$(mktemp -d)
trap 'rm -rf "$scratch"' EXIT
trap 'exit 1' HUP INT TERM
root=$scratch/root
mkdir -p "$root/dev" "$root/tmp" "$root/usr/bin" "$root/usr/sbin"

tar -cf "$scratch/guest.tar" -C "$world" rescue libexec/ld-elf.so.1 \
	usr/bin/awk usr/bin/grep usr/lib/libregex.so.1 \
	usr/sbin/usbconfig usr/sbin/devctl usr/lib/libusb.so.3 usr/lib/libdevctl.so.5 lib/libthr.so.3 \
	lib/libc.so.7 lib/libsys.so.7 lib/libm.so.5 lib/libmd.so.7 \
	lib/libcasper.so.1 lib/libcap_fileargs.so.1 lib/libnv.so.1
tar -xf "$scratch/guest.tar" -C "$root"
tar -cf "$scratch/etc.tar" -C "$fb/mfs" etc
tar -xf "$scratch/etc.tar" -C "$root"
cp "$world/sbin/sha256" "$root/usr/bin/sha256"
cp "$fb/usb0-dart.rc" "$root/etc/rc"
printf '/dev/md0 / ufs rw 0 0\n' > "$root/etc/fstab"
# Validate the selected tools and their transitive libraries before booting.
for binary in "$root"/usr/bin/* "$root"/usr/sbin/* "$root"/lib/*.so.* "$root"/usr/lib/*.so.*; do
	readelf -d "$binary" > "$scratch/needed"
	for library in $(sed -n 's/.*NEEDED.*\[\(.*\)\]/\1/p' "$scratch/needed"); do
		[ -f "$root/lib/$library" ] || [ -f "$root/usr/lib/$library" ] || {
			echo "Missing $library required by $binary" >&2
			exit 1
		}
	done
done
mtree -c -k type,mode,link,uid,gid -p "$root" > "$scratch/mfs.spec"
sed -E 's/uid=[0-9]+/uid=0/g; s/gid=[0-9]+/gid=0/g' "$scratch/mfs.spec" > "$scratch/root.spec"
makefs -t ffs -o version=2 -B little -s 32m -F "$scratch/root.spec" "$scratch/mfsroot.img" "$root"
gzip -1 -c "$scratch/mfsroot.img" > "$output"
