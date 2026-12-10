#!/bin/sh
# Copy dynamic userland tools from base.txz into mfs/usr/{bin,sbin} with their shared libraries (resolved
# transitively via readelf NEEDED), plus ld-elf.so.1 and the termcap db. Rerun mkmfs.sh afterwards.
set -e
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
. "$ROOT/tools/env.sh"
FB=$HV
BINS="usr/bin/uname bin/ps usr/bin/grep usr/bin/egrep usr/bin/od usr/bin/hd usr/bin/hexdump usr/bin/top
usr/bin/less usr/bin/head usr/bin/tail usr/bin/wc usr/bin/vmstat bin/df usr/bin/vi usr/bin/ex
sbin/nvmecontrol usr/bin/uptime usr/bin/w usr/bin/env usr/bin/which usr/bin/find usr/bin/xargs
usr/bin/sort usr/bin/tr usr/bin/cut usr/bin/sed usr/bin/awk usr/bin/more usr/sbin/pciconf
usr/sbin/devinfo usr/bin/procstat usr/sbin/iostat usr/sbin/vidcontrol usr/sbin/wpa_supplicant
usr/sbin/wpa_cli usr/sbin/ngctl usr/sbin/hccontrol usr/sbin/l2control usr/sbin/l2ping
usr/sbin/hcsecd usr/sbin/sdpcontrol usr/sbin/sdpd usr/sbin/ofwdump"
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
tar xf $FB/dl/base.txz -C "$T" ./lib ./usr/lib ./libexec/ld-elf.so.1 ./usr/share/misc/termcap.db \
	$(for b in $BINS; do echo ./$b; done) 2>/dev/null || true

# mfs/bin and mfs/sbin are symlinks to rescue: install binaries into usr/bin or usr/sbin instead.
dest() { case $1 in bin/*) echo usr/$1 ;; sbin/*) echo usr/$1 ;; *) echo $1 ;; esac; }
copy() {
	d=$(dest $1)
	[ -e "$FB/mfs/$d" ] || { mkdir -p "$FB/mfs/$(dirname $d)"; cp -p "$T/$1" "$FB/mfs/$d"; }
}
need() { readelf -d "$T/$1" 2>/dev/null | sed -n 's/.*NEEDED.*\[\(.*\)\]/\1/p'; }
libpath() { for d in lib usr/lib; do [ -e "$T/$d/$1" ] && { echo $d/$1; return; }; done; echo "missing lib $1" >&2; }

todo=""
for b in $BINS; do [ -e "$T/$b" ] && { copy $b; todo="$todo $b"; } || echo "missing $b" >&2; done
seen=" "
while [ -n "$todo" ]; do
	next=""
	for f in $todo; do
		for l in $(need $f); do
			case "$seen" in *" $l "*) continue ;; esac
			seen="$seen$l "
			p=$(libpath $l); [ -n "$p" ] && { copy $p; next="$next $p"; }
		done
	done
	todo=$next
done
copy libexec/ld-elf.so.1
copy usr/share/misc/termcap.db
du -sh $FB/mfs
