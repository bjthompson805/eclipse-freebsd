#!/rescue/sh
# init_script of the live image's RAM root (tools/installer/mkinstaller.sh):
# init(8) runs it first, then chroots into /live (init_chroot) and boots the
# live system from there with its own /etc/rc.
#
# The loader booted the image's FAT boot slice (s1), which U-Boot read into
# memory from the FAT partition m1n1's menu found the image on; U-Boot passes
# that partition and the file name as eclipse.installer_part and
# eclipse.installer_file. This attaches the same file again, read-only, and
# mounts its compressed root (s2, geom_uzip) on /live. The root stays
# read-only: what the live system changes lives in memory (/rw, a tmpfs) and
# is gone at the next boot. The image file itself is never written.
#
# On failure it leaves init in this RAM root (init_chroot unset), which then
# starts a single-user shell with the message above it.
PATH=/rescue
export PATH

fail()
{
	echo
	echo "The live system could not be started: $*"
	echo "A shell in its RAM root follows; type 'reboot' to restart."
	kenv -u init_chroot > /dev/null 2>&1
	exit 1
}

part=$(kenv -q eclipse.installer_part)
file=$(kenv -q eclipse.installer_file)
[ -n "$part" ] && [ -n "$file" ] || fail "U-Boot did not say where the image was read from."

# The SSD (ANS) attaches after the kernel starts.
i=0
while [ ! -e /dev/nda0p"$part" ] && [ $i -lt 60 ]; do
	sleep 1
	i=$((i + 1))
done
mount -t msdosfs -o ro /dev/nda0p"$part" /transfer ||
    fail "partition $part (nda0p$part) could not be mounted."
[ -f "/transfer/$file" ] || fail "$file is not on partition $part."
md=$(mdconfig -a -t vnode -o readonly -f "/transfer/$file") ||
    fail "$file could not be attached."
i=0
while [ ! -e "/dev/${md}s2.uzip" ] && [ $i -lt 10 ]; do
	sleep 1
	i=$((i + 1))
done
mount -r "/dev/${md}s2.uzip" /live || fail "the root (${md}s2.uzip) could not be mounted."

# The boot slice's /boot (kernel, modules, loader settings) is the live
# system's /boot, so the image carries the kernel once.
mount -t msdosfs -o ro "/dev/${md}s1" /bootfs || fail "the boot slice (${md}s1) could not be mounted."
mount -t nullfs -o ro /bootfs/boot /live/boot || fail "/boot could not be mounted."

# What the live system writes: copies of /etc, /var, /root and /home (the
# recovery user's settings, caches and downloads) in memory.
mount -t tmpfs tmpfs /live/rw || fail "no memory file system for /rw."
for d in etc var root home; do
	cp -Rp "/live/$d" "/live/rw/$d" && mount -t nullfs "/live/rw/$d" "/live/$d" ||
	    fail "/$d could not be made writable."
done
mount -t tmpfs tmpfs /live/tmp || fail "no memory file system for /tmp."
chmod 1777 /live/tmp

# The transfer partition, read-only, where the live system expects it.
mount -t nullfs -o ro /transfer /live/media/transfer ||
    fail "the transfer partition could not be mounted in the live system."
mount -t devfs devfs /live/dev || fail "/dev could not be mounted."
kenv eclipse.live_md="$md" > /dev/null

# The Mac's firmware (Wi-Fi and Bluetooth, the trackpad, the camera), at the
# first start: the image ships without it. When the boot slice has none and
# the transfer partition has fetch-firmware-macos-metal.sh's firmware/, the
# image's eclipse-firmware makes it into the boot slice's
# /boot/firmware/apple, with loader settings that preload it at the next
# starts; this is the only write to the image. This start the drivers have
# already looked for it (they do as the kernel's root, this RAM root, is
# mounted): it is copied to the RAM root's /boot/firmware/apple, where they
# look, and they are told to load it (load_firmware), so it works now,
# without a restart.
fwlog=/live/var/log/eclipse-firmware.log
add_firmware()
{
	local md2 f n=0 conf=/live/rw/bootslice/boot/loader.conf.d/firmware.conf

	mount -u -o rw /transfer || return 1
	md2=$(mdconfig -a -t vnode -f "/transfer/$file") || { mount -u -o ro /transfer; return 1; }
	mkdir -p /live/rw/bootslice
	if mount -t msdosfs "/dev/${md2}s1" /live/rw/bootslice; then
		chroot /live /usr/local/sbin/eclipse-firmware -n -s /media/transfer/firmware \
		    -d /rw/bootslice/boot/firmware/apple > "$fwlog" 2>&1
		mkdir -p /live/rw/bootslice/boot/loader.conf.d
		: > "$conf.new"
		for f in /live/rw/bootslice/boot/firmware/apple/*; do
			[ -f "$f" ] || continue
			n=$((n + 1))
			printf 'eclipse_fw%d_load="YES"\neclipse_fw%d_type="firmware"\neclipse_fw%d_name="/boot/firmware/apple/%s"\n' \
			    $n $n $n "${f##*/}" >> "$conf.new"
			cp "$f" /boot/firmware/apple/
		done
		if [ $n -gt 0 ]; then
			mv "$conf.new" "$conf"
		else
			rm -f "$conf.new"
		fi
		umount /live/rw/bootslice
	fi
	mdconfig -d -u "${md2#md}"
	mount -u -o ro /transfer
	[ $n -gt 0 ]
}
if [ ! -f /bootfs/boot/loader.conf.d/firmware.conf ] && [ -f /transfer/firmware/info.txt ]; then
	echo
	printf "Setting up this Mac's firmware (first start only)... "
	mount -t tmpfs tmpfs /boot/firmware/apple
	if add_firmware; then
		sysctl -q dev.apple_n1.0.load_firmware=1 dev.apple_mtp.0.load_firmware=1 > /dev/null 2>&1
		echo "done."
	else
		echo "failed."
		echo "The live system starts without it: no Wi-Fi, Bluetooth or trackpad."
		echo "What went wrong is in /var/log/eclipse-firmware.log."
		sleep 10
	fi
	echo
fi
exit 0
