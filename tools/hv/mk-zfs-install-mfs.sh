#!/bin/sh
# Build the RAM root that installs FreeBSD on ZFS in the partition macOS
# set aside for it (zfs-install.rc).
# Usage: TARGET_UUID=<GPT UUID> mk-zfs-install-mfs.sh /path/to/mfsroot.gz [installworld]
#   TARGET_UUID: the partition's GPT UUID; in macOS, the "Disk / Partition
#   UUID" that `diskutil info` shows for it (docs/install.md).
# The payload: base.tar from the installworld METALOG (its owners, modes and
# flags), kernel.tar (the kernel, its modules, the DRM set), config.tar,
# and an mtree spec with SHA-256 digests of the result.
set -eu
output=${1:?supply the output mfsroot.gz path}
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
. "$ROOT/tools/env.sh"
: "${TARGET_UUID:?set TARGET_UUID to the FreeBSD partition's GPT UUID}"
fb=$HV
world=${2:-$OBJ/world}
kobj=$KOBJ
scratch=$(mktemp -d)
trap 'rm -rf "$scratch"' EXIT
trap 'exit 1' HUP INT TERM
root=$scratch/root
install=$root/install
mkdir -p "$root/dev" "$root/tmp" "$root/mnt" "$root/usr/bin" "$root/boot/kernel" \
	"$install"

# The installed system.
# The release's base set: debug files, tests and lib32 are separate sets.
grep -Ev '^\./usr/(lib/debug|tests|lib32)(/| )' "$world/METALOG" > "$scratch/base.metalog"
(cd "$world" && tar -cf "$install/base.tar" "@$scratch/base.metalog")
kstage=$scratch/kernel
mkdir -p "$kstage/boot/kernel" "$kstage/boot/modules"
cp "$kobj/kernel" "$kstage/boot/kernel/kernel"
find "$kobj/modules" -name '*.ko' -exec cp {} "$kstage/boot/kernel/" \;
kldxref "$kstage/boot/kernel"
find "$OBJ/drm-kmod" -name '*.ko' -exec cp {} "$kstage/boot/modules/" \;
# This Mac's firmware (Wi-Fi/Bluetooth, trackpad, camera; tools/firmware),
# and the device-tree overlays loader.conf names.
if [ -d "$DL/firmware/apple" ]; then
	mkdir -p "$kstage/boot/firmware/apple"
	cp "$DL"/firmware/apple/* "$kstage/boot/firmware/apple/"
else
	echo "warning: no firmware in $DL/firmware/apple (see tools/firmware/README.md)" >&2
fi
if [ -d "$OBJ/dtb/overlays" ]; then
	mkdir -p "$kstage/boot/dtb/overlays"
	cp "$OBJ"/dtb/overlays/*.dtbo "$kstage/boot/dtb/overlays/"
fi
kldxref "$kstage/boot/modules"
tar -cf "$install/kernel.tar" --uid 0 --gid 0 -C "$kstage" boot
cstage=$scratch/config
mkdir -p "$cstage/etc" "$cstage/boot"
printf '# ZFS datasets mount themselves.\n' > "$cstage/etc/fstab"
cat > "$cstage/etc/rc.conf" <<'EOF'
hostname="eclipse"
zfs_enable="YES"
EOF
# Root on ZFS; zroot-config.sh (the first package batch) adds the M5 loader
# settings from system/loader.conf. No vfs.root.mountfrom: the loader takes
# the root from the boot environment it booted, and a fixed one would mount
# zroot/ROOT/default under any other boot environment's kernel.
printf 'zfs_load="YES"\n' > "$cstage/boot/loader.conf"
tar -cf "$install/config.tar" --uid 0 --gid 0 -C "$cstage" etc boot
# The staged CTS (tests/gpu/cts/build.sh), unpacked into zroot/cts after the
# system is verified.
if [ -f "$OBJ/cts-stage/cts.tar" ]; then cp "$OBJ/cts-stage/cts.tar" "$install/cts.tar"; fi
printf '%s\n' "$TARGET_UUID" > "$install/target-uuid"

# The expected tree: extract the three tars as they will land, and digest it.
expect=$scratch/expect
mkdir -p "$expect"
for t in base kernel config; do
	tar -xf "$install/$t.tar" -C "$expect"
done
mtree -c -n -k type,size,link,sha256digest -p "$expect" > "$install/target.mtree"
# The 4 KiB kernel's early map holds kernel and preloads in 1 GiB: keep the
# RAM root small by compressing its payload.
for t in base kernel config; do
	gzip -1 "$install/$t.tar"
done

# The RAM root's own tools: /rescue, plus mtree, ZFS and their libraries.
tar -cf "$scratch/guest.tar" -C "$world" rescue libexec/ld-elf.so.1 \
	usr/sbin/mtree usr/bin/awk usr/bin/grep usr/bin/cut usr/bin/tr usr/bin/od usr/bin/cmp usr/bin/wc \
	usr/sbin/diskinfo usr/sbin/trim \
	lib/libc.so.7 lib/libsys.so.7 lib/libm.so.5 lib/libmd.so.7 lib/libutil.so.10 \
	usr/lib/libregex.so.1 lib/libcasper.so.1 \
	lib/libcap_fileargs.so.1 lib/libnv.so.1 lib/libcrypto.so.35 lib/libz.so.6 \
	lib/libthr.so.3 lib/libxo.so.0
tar -xf "$scratch/guest.tar" -C "$root"
mv "$root/usr/sbin/mtree" "$root/usr/sbin/diskinfo" "$root/usr/sbin/trim" "$root/usr/bin/"
cp "$kstage/boot/kernel/zfs.ko" "$root/boot/kernel/"
cp "$world/sbin/sha256" "$root/usr/bin/sha256"
tar -cf "$scratch/etc.tar" -C "$fb/mfs" etc
tar -xf "$scratch/etc.tar" -C "$root"
cp "${ZFS_RC:-$ROOT/tools/hv/zfs-install.rc}" "$root/etc/rc"
printf '/dev/md0 / ufs rw 0 0\n' > "$root/etc/fstab"
for binary in "$root"/usr/bin/* "$root"/lib/*.so.* "$root"/usr/lib/*.so.*; do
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
size=$(du -Asm "$root" | awk '{ print int($1 * 1.1) + 64 }')
makefs -t ffs -o version=2 -B little -s "${size}m" -F "$scratch/root.spec" \
	"$scratch/mfsroot.img" "$root"
gzip -1 -c "$scratch/mfsroot.img" > "$output"
ls -la "$output"
echo "RAM root ${size} MiB; target $(grep -c 'sha256digest' "$install/target.mtree") files"
