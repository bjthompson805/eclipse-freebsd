#!/bin/sh
# Starts or stops Darling's launchd as the system launchd of the Darling
# root's programs (mach.ko + darwin.ko). It starts as root only to publish
# its bootstrap port as mach.ko's host-wide one (HOST_BOOTSTRAP_PORT), then
# runs as the invoking user, and so does every job it starts.
#
#   sh launchd.sh start | stop | status
set -e
# With the darwin service installed (rc.d/darwin, started at boot), it owns
# launchd: hand the command to it.
if [ -x /usr/local/etc/rc.d/darwin ]; then
	case "$1" in
	start|stop) exec sudo service darwin "$1" ;;
	status) exec service darwin status ;;
	esac
fi
L=/compat/darling/sbin/launchd
U=${SUDO_USER:-$(id -un)}
LOG=/tmp/darling-launchd.$U.log

case "$1" in
start)
	if pgrep -f "^$L" > /dev/null; then
		echo "Darling launchd is running"
		exit 0
	fi
	# The system MDS databases (CSSM's module directory), which a root
	# securityd installs at boot on macOS. securityd runs as the user here,
	# and a user's MDS only copies the system ones, so install them once.
	if [ ! -f /compat/darling/private/var/db/mds/system/mdsDirectory.db ]; then
		sudo /compat/darling/usr/bin/security install-mds
	fi
	sudo daemon -o "$LOG" env DARLING_NONROOT=1 DARLING_HOST_BOOTSTRAP=1 \
	    DARLING_LAUNCHD_USER="$U" "$L"
	sleep 1
	pgrep -lf "^$L" || { echo "launchd did not start; see $LOG"; exit 1; }
	;;
stop)
	# launchd's jobs are its children; SIGTERM lets it stop them. Jobs
	# still there after launchd has gone (trustd and secd were) would be
	# orphans holding Mach state, which keeps mach.ko from unloading:
	# they get SIGKILL too.
	P=$(pgrep -f "^$L" || true)
	[ -n "$P" ] || exit 0
	KIDS=$(pgrep -P "$P" || true)
	kill -TERM $P 2>/dev/null || true
	sleep 2
	kill -KILL $P 2>/dev/null || true
	[ -z "$KIDS" ] || kill -KILL $KIDS 2>/dev/null || true
	;;
status)
	pgrep -lf "^$L" || echo "Darling launchd is not running"
	;;
*)
	echo "usage: $0 start | stop | status" >&2
	exit 2
	;;
esac
