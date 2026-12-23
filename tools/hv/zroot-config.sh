#!/bin/sh
# System configuration for the zroot install, run chrooted into it by
# pkg-install.rc (CONFIG_SH of mk-pkg-install-mfs.sh). Idempotent.
# Its inputs sit next to it (mk-pkg-install-mfs.sh puts them there):
#   user             the login to create (INSTALL_USER, default your own)
#   authorized_keys  that user's SSH key (your ~/.ssh/id_ed25519.pub)
#   loader.wifi      hw.apple_n1.ssid/pmk (WIFI_SSID, WIFI_PMK in local.env)
#   loader.conf      system/loader.conf: the M5 loader settings
#   rc.d/            system/rc.d: n1w0 (DHCP once Wi-Fi is up), darwin
set -u
here=$(dirname "$0")
user=$(cat "$here/user")
echo "--- zroot config"
# The M5 loader settings and the Wi-Fi tunables (the ZFS install left both out).
grep -q '^# Eclipse FreeBSD' /boot/loader.conf || cat "$here/loader.conf" >> /boot/loader.conf
if [ -s "$here/loader.wifi" ] && ! grep -q '^hw.apple_n1.ssid=' /boot/loader.conf; then
	cat "$here/loader.wifi" >> /boot/loader.conf
fi
install -m 555 "$here"/rc.d/* /usr/local/etc/rc.d/
# Network on n1w0, SSH, and what a Hyprland session needs.
sysrc ifconfig_n1w0="DHCP" n1w0_enable="YES" sshd_enable="YES" dbus_enable="YES" \
    seatd_enable="YES" defaultroute_delay="0"
# The user: key-only login until a password is set (passwd over SSH).
if ! pw usershow "$user" > /dev/null 2>&1; then
	pw useradd "$user" -m -G wheel,video,operator -s /bin/sh
fi
install -d -o "$user" -g "$user" -m 700 "/home/$user/.ssh"
install -o "$user" -g "$user" -m 600 "$here/authorized_keys" \
	"/home/$user/.ssh/authorized_keys"
grep -E '^(hw.apple_n1.ssid|zfs_load|vfs.root)' /boot/loader.conf
sysrc -a | grep -E 'n1w0|sshd|dbus|seatd'
id "$user"
