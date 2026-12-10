#!/bin/sh
# Build the RAM roots that install aarch64 packages into zroot on nda0p3
# (pkg-install.rc), one RAM root per batch.
# Usage: mk-pkg-install-mfs.sh <package dir> <output dir> [MiB per batch]
# The packages (pkg fetch -d, ABI FreeBSD:15:aarch64) are sorted so that
# every package follows its dependencies, then cut into batches of about the
# given size: each batch needs only packages from itself and earlier
# batches. Writes <output dir>/pkgs-<n>.mfsroot.gz.
# TARGET_UUID: the zroot partition's GPT UUID, as for mk-zfs-install-mfs.sh.
set -eu
pkgdir=${1:?supply the package directory}
outdir=${2:?supply the output directory}
batch_mib=${3:-300}
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
. "$ROOT/tools/env.sh"
: "${TARGET_UUID:?set TARGET_UUID to the zroot partition's GPT UUID}"
fb=$HV
world=$OBJ/world
kobj=$KOBJ
scratch=$(mktemp -d)
trap 'rm -rf "$scratch"' EXIT
trap 'exit 1' HUP INT TERM
mkdir -p "$outdir"

# PREINSTALLED: a package directory already installed by earlier batches.
# Its package names are left out and count as satisfied dependencies.
: > "$scratch/preinstalled"
if [ -n "${PREINSTALLED:-}" ]; then
	for f in "$PREINSTALLED"/*.pkg; do
		pkg query -F "$f" '%n'
	done > "$scratch/preinstalled"
fi
# name<TAB>file<TAB>bytes<TAB>dependency names, for every package.
for f in "$pkgdir"/*.pkg; do
	grep -qxF -- "$(pkg query -F "$f" '%n')" "$scratch/preinstalled" && continue
	name=$(pkg query -F "$f" '%n')
	deps=$(pkg query -F "$f" '%dn' | tr '\n' ' ')
	printf '%s\t%s\t%s\t%s\n' "$name" "$f" "$(stat -f %z "$f")" "$deps"
done > "$scratch/index"
python3 -I - "$scratch/index" "$batch_mib" "$scratch/preinstalled" > "$scratch/batches" <<'EOF'
import sys
rows = [l.rstrip("\n").split("\t") for l in open(sys.argv[1])]
pkgs = {r[0]: (r[1], int(r[2]), r[3].split()) for r in rows}
order, seen = [], set(l.strip() for l in open(sys.argv[3]))
for n in seen:
    pkgs.setdefault(n, ("", 0, []))
def visit(n, stack=()):
    if n in seen or n not in pkgs:
        if n not in pkgs:
            sys.exit(f"missing dependency {n} (of {stack[-1] if stack else '?'})")
        return
    if n in stack:
        sys.exit(f"dependency cycle at {n}")
    for d in pkgs[n][2]:
        visit(d, stack + (n,))
    seen.add(n)
    order.append(n)
# pkg itself first: its pkg-static installs the rest.
for n in ["pkg"] + sorted(pkgs):
    visit(n)
limit, batch, size = int(sys.argv[2]) << 20, 1, 0
for n in order:
    if size and size + pkgs[n][1] > limit:
        batch, size = batch + 1, 0
    size += pkgs[n][1]
    print(batch, pkgs[n][0])
EOF
nbatches=$(tail -1 "$scratch/batches" | cut -d' ' -f1)
echo "$(wc -l < "$scratch/batches") packages in $nbatches batches"

# The RAM root's own tools, as for the ZFS install.
base=$scratch/base
mkdir -p "$base/dev" "$base/tmp" "$base/mnt" "$base/usr/bin" "$base/boot/kernel"
tar -cf "$scratch/guest.tar" -C "$world" rescue libexec/ld-elf.so.1 \
	usr/bin/awk usr/bin/grep usr/bin/cut usr/bin/tr usr/bin/wc usr/sbin/chroot \
	lib/libc.so.7 lib/libsys.so.7 lib/libm.so.5 lib/libmd.so.7 lib/libutil.so.10 \
	usr/lib/libregex.so.1 lib/libxo.so.0
tar -xf "$scratch/guest.tar" -C "$base"
mv "$base/usr/sbin/chroot" "$base/usr/bin/"
cp "$(find "$kobj/modules" -name zfs.ko | head -1)" "$base/boot/kernel/"
tar -cf "$scratch/etc.tar" -C "$fb/mfs" etc
tar -xf "$scratch/etc.tar" -C "$base"
cp "$ROOT/tools/hv/pkg-install.rc" "$base/etc/rc"
printf '/dev/md0 / ufs rw 0 0\n' > "$base/etc/fstab"
# pkg-static from the pkg package: a static binary, no libraries.
pkgfile=
for f in "$pkgdir"/pkg-[0-9]*.pkg ${PREINSTALLED:+"$PREINSTALLED"/pkg-[0-9]*.pkg}; do
	[ -f "$f" ] && [ "$(pkg query -F "$f" '%n')" = pkg ] && pkgfile=$f
done
[ -n "$pkgfile" ] || { echo "no pkg package for pkg-static" >&2; exit 1; }
tar -xf "$pkgfile" -C "$scratch" /usr/local/sbin/pkg-static
mkdir -p "$base/install"
cp "$scratch/usr/local/sbin/pkg-static" "$base/install/pkg-static"
printf '%s\n' "$TARGET_UUID" > "$base/install/target-uuid"

n=1
while [ "$n" -le "$nbatches" ]; do
	root=$scratch/root-$n
	rm -rf "$root"
	mkdir -p "$root"
	# tar, not cp -R: /rescue is one binary under many hard links.
	tar -cf - -C "$base" . | tar -xpf - -C "$root"
	mkdir -p "$root/install/pkgs"
	: > "$root/install/order"
	awk -v n="$n" '$1 == n { print $2 }' "$scratch/batches" | while read -r f; do
		cp "$f" "$root/install/pkgs/"
		basename "$f" >> "$root/install/order"
	done
	printf '%s of %s\n' "$n" "$nbatches" > "$root/install/batch"
	# OVERLAY (a .tar.xz over the packages) rides on the last batch.
	if [ "$n" = "$nbatches" ] && [ -n "${OVERLAY:-}" ]; then
		cp "$OVERLAY" "$root/install/overlay.tar.xz"
	fi
	# CONFIG_SH (zroot-config.sh) rides on the first batch, with its
	# inputs: the user to create (INSTALL_USER, default yours) and your
	# SSH key, the Wi-Fi tunables (WIFI_SSID and WIFI_PMK from local.env),
	# system/loader.conf and the rc.d scripts.
	if [ "$n" = 1 ] && [ -n "${CONFIG_SH:-}" ]; then
		mkdir -p "$root/install/config/rc.d"
		cp "$CONFIG_SH" "$root/install/config/zroot-config.sh"
		printf '%s\n' "${INSTALL_USER:-$USER}" > "$root/install/config/user"
		if [ -n "${WIFI_SSID:-}" ]; then
			printf 'hw.apple_n1.ssid="%s"\nhw.apple_n1.pmk="%s"\n' "$WIFI_SSID" "${WIFI_PMK:?}"
		fi > "$root/install/config/loader.wifi"
		cp "$ROOT/system/loader.conf" "$root/install/config/loader.conf"
		cp "$ROOT"/system/rc.d/* "$root/install/config/rc.d/"
		cat "${SSH_KEY:-$HOME/.ssh/id_ed25519.pub}" > "$root/install/config/authorized_keys"
	fi
	mtree -c -k type,mode,link,uid,gid -p "$root" |
	    sed -E 's/uid=[0-9]+/uid=0/g; s/gid=[0-9]+/gid=0/g' > "$scratch/root.spec"
	size=$(du -Asm "$root" | awk '{ print int($1 * 1.1) + 64 }')
	makefs -t ffs -o version=2 -B little -s "${size}m" -F "$scratch/root.spec" \
	    "$scratch/mfsroot.img" "$root"
	gzip -1 -c "$scratch/mfsroot.img" > "$outdir/pkgs-$n.mfsroot.gz"
	echo "batch $n: $(wc -l < "$root/install/order") packages, RAM root ${size} MiB"
	rm -rf "$root" "$scratch/mfsroot.img"
	n=$((n + 1))
done
ls -la "$outdir"
