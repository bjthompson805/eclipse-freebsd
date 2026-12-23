#!/bin/sh
# Create the hypervisor workflow's trees in $HV from FreeBSD's arm64 release
# sets (or from a world you built, WORLD=$OBJ/world):
#   $HV/dl    base.txz and kernel.txz (checked against the release MANIFEST)
#   $HV/root  both sets extracted (the stock GENERIC kernel, loader files)
#   $HV/fat   the FAT boot tree: loader.efi as EFI/BOOT/BOOTAA64.EFI,
#             boot/{lua,defaults,fonts}, a kernel slot, tools/hv/loader.conf
#   $HV/mfs   the RAM root: /rescue and /etc from base.txz (bin and sbin
#             link to rescue), tools/hv/mfs/etc on top
# Then: mfs-extras.sh (more tools in the RAM root), mkmfs.sh (pack it),
# run.sh (boot a kernel under the hypervisor).
# Wi-Fi in the RAM root: WIFI_SSID and WIFI_PMK in local.env go into the
# FAT tree's loader.conf.
set -eu
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
. "$ROOT/tools/env.sh"
REL=${FREEBSD_RELEASE:-15.1-RELEASE}
URL=${FREEBSD_MIRROR:-https://download.freebsd.org/releases}/arm64/aarch64/$REL
mkdir -p "$HV/dl" "$HV/root" "$HV/fat/EFI/BOOT" "$HV/fat/boot/kernel" "$HV/mfs"
cd "$HV/dl"
for f in MANIFEST base.txz kernel.txz; do
	[ -f "$f" ] || fetch -q "$URL/$f"
done
for f in base.txz kernel.txz; do
	want=$(awk -v f="$f" '$1 == f { print $2 }' MANIFEST)
	[ "$(sha256 -q "$f")" = "$want" ] || { echo "$f: checksum mismatch" >&2; exit 1; }
done
[ -x "$HV/root/rescue/sh" ] || for f in base.txz kernel.txz; do tar -xf "$f" -C "$HV/root"; done

cp "$HV/root/boot/loader.efi" "$HV/fat/EFI/BOOT/BOOTAA64.EFI"
for d in lua defaults fonts; do
	cp -R "$HV/root/boot/$d" "$HV/fat/boot/"
done
[ -f "$HV/fat/boot/kernel/kernel" ] || cp "$HV/root/boot/kernel/kernel" "$HV/fat/boot/kernel/"
{
	cat "$ROOT/tools/hv/loader.conf"
	if [ -n "${WIFI_SSID:-}" ]; then
		printf 'hw.apple_n1.ssid="%s"\nhw.apple_n1.pmk="%s"\n' "$WIFI_SSID" "${WIFI_PMK:?}"
	fi
} > "$HV/fat/boot/loader.conf"

if [ ! -x "$HV/mfs/rescue/sh" ]; then
	(cd "$HV/root" && tar -cf - rescue etc) | tar -xpf - -C "$HV/mfs"
	ln -sf rescue "$HV/mfs/bin"
	ln -sf rescue "$HV/mfs/sbin"
	mkdir -p "$HV/mfs/dev" "$HV/mfs/tmp" "$HV/mfs/mnt" "$HV/mfs/boot/modules" \
	    "$HV/mfs/usr/bin" "$HV/mfs/usr/sbin" "$HV/mfs/var"
fi
cp -p "$ROOT"/tools/hv/mfs/etc/* "$HV/mfs/etc/"
echo "== $HV ready: next mfs-extras.sh, mkmfs.sh, run.sh"
