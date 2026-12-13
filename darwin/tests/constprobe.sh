#!/bin/sh
# Compares Darwin's and FreeBSD's constants and structure layouts without
# running anything: constprobe.c is compiled once against Darling's SDK and
# once against /usr/include, and each object's table is read back with
# llvm-objdump. A name one side can't compile (a type it lacks) is left out
# of that side's table.
# Output: name, Darwin value, FreeBSD value ("-" when a side lacks it).
# Usage: sh constprobe.sh ioctl|socket|pathconf [outdir]
set -e
cd "$(dirname "$0")"
ROOT=$(cd ../.. && pwd)
. "$ROOT/tools/env.sh"
SDK=$DARLING_SDK
SET=$1
O=${2:-${TMPDIR:-/tmp}/constprobe}/$SET
mkdir -p "$O"
DI=$SDK/usr/include
FI=/usr/include

# names: every "#define NAME ..." where "NAME ..." matches $2, in headers $1
# (both sides)
names() {
	for h in $1; do
		for root in $DI $FI; do
			[ -f "$root/$h" ] || continue
			grep -E "^#[[:space:]]*define[[:space:]]+$2" \
			    "$root/$h" | awk '{ print $2 }'
		done
	done | sort -u | while read -r n; do
		printf '#ifdef %s\nE(%s)\n#endif\n' "$n" "$n"
	done
}

case $SET in
ioctl)
	INC="sys/ioctl.h sys/filio.h sys/mman.h sys/time.h termios.h"
	names "sys/ttycom.h sys/filio.h" '[A-Z][A-Z0-9_]*[[:space:]]+_IO' |
	    grep -v -E '_(32|64)\)$' > "$O/constprobe.list.0"
	;;
socket)
	INC="sys/types.h sys/socket.h sys/un.h netinet/in.h netinet/tcp.h"
	names "sys/socket.h sys/un.h netinet/in.h netinet6/in6.h netinet/tcp.h" \
	    '(AF|PF|SOCK|SO|SOL|SCM|MSG|SHUT|IPPROTO|IP|IPV6|TCP|MCAST|INADDR|SOMAXCONN|INET6?_ADDRSTRLEN)[A-Z0-9_]*[[:space:]]' \
	    > "$O/constprobe.list.0"
	cat >> "$O/constprobe.list.0" <<-'EOF'
	SZ(struct sockaddr)
	SZ(struct sockaddr_in)
	SZ(struct sockaddr_in6)
	SZ(struct sockaddr_un)
	SZ(struct sockaddr_storage)
	SZ(struct in6_addr)
	OFF(struct sockaddr_in6, sin6_flowinfo)
	OFF(struct sockaddr_in6, sin6_addr)
	OFF(struct sockaddr_in6, sin6_scope_id)
	OFF(struct sockaddr_un, sun_path)
	SZ(struct msghdr)
	OFF(struct msghdr, msg_namelen)
	OFF(struct msghdr, msg_iov)
	OFF(struct msghdr, msg_iovlen)
	OFF(struct msghdr, msg_control)
	OFF(struct msghdr, msg_controllen)
	OFF(struct msghdr, msg_flags)
	SZ(struct cmsghdr)
	E(CMSG_LEN(0))
	E(CMSG_SPACE(1))
	E(CMSG_SPACE(sizeof(int)))
	E(CMSG_SPACE(sizeof(struct timeval)))
	SZ(struct linger)
	SZ(struct ip_mreq)
	SZ(struct ipv6_mreq)
	SZ(struct timeval)
	EOF
	;;
pathconf)
	INC="unistd.h"
	names "unistd.h sys/unistd.h" '_PC_[A-Z0-9_]*[[:space:]]' \
	    > "$O/constprobe.list.0"
	;;
machstate)
	# Darwin only (FreeBSD has no <mach/...>): arm64 thread state flavors,
	# their counts and layouts, and the exception constants.
	INC="mach/mach.h mach/thread_status.h mach/exception_types.h"
	{
		names "mach/arm/thread_status.h" \
		    'ARM_[A-Z0-9_]*(STATE|STATE64|STATE32)(_COUNT)?[[:space:]]'
		names "mach/exception_types.h mach/arm/exception.h" \
		    '(EXC|EXCEPTION|MACH_EXCEPTION)_[A-Z0-9_]*[[:space:]]'
		names "mach/arm/thread_state.h" 'THREAD_STATE_MAX[[:space:]]'
		names "mach/thread_info.h" \
		    '(THREAD_BASIC_INFO|THREAD_IDENTIFIER_INFO|THREAD_EXTENDED_INFO|TH_STATE|TH_FLAGS)[A-Z0-9_]*[[:space:]]'
		cat <<-'EOF'
		SZ(arm_thread_state64_t)
		SZ(arm_neon_state64_t)
		OFF(arm_neon_state64_t, __fpsr)
		OFF(arm_neon_state64_t, __fpcr)
		SZ(arm_exception_state64_t)
		SZ(arm_debug_state64_t)
		OFF(arm_debug_state64_t, __mdscr_el1)
		SZ(arm_unified_thread_state_t)
		OFF(arm_unified_thread_state_t, ts_64)
		SZ(struct thread_basic_info)
		OFF(struct thread_basic_info, cpu_usage)
		OFF(struct thread_basic_info, policy)
		OFF(struct thread_basic_info, run_state)
		OFF(struct thread_basic_info, flags)
		OFF(struct thread_basic_info, suspend_count)
		OFF(struct thread_basic_info, sleep_time)
		SZ(struct thread_identifier_info)
		EOF
	} > "$O/constprobe.list.0"
	;;
*)
	echo "usage: constprobe.sh ioctl|socket|pathconf|machstate [outdir]" >&2
	exit 2
	;;
esac
for h in $INC; do
	printf '#if __has_include(<%s>)\n#include <%s>\n#endif\n' "$h" "$h"
done > "$O/constprobe.inc"

# Compile; drop the list lines a side can't compile and try again.
build() {	# side cc... ; leaves $O/$side.o
	side=$1
	shift
	cp "$O/constprobe.list.0" "$O/$side.list"
	for try in 1 2 3 4 5; do
		rm -rf "$O/$side.d"
		mkdir "$O/$side.d"
		cp "$O/constprobe.inc" "$O/$side.d/"
		cp "$O/$side.list" "$O/$side.d/constprobe.list"
		if "$@" -I"$O/$side.d" -c constprobe.c -o "$O/$side.o" \
		    2> "$O/$side.err"; then
			return 0
		fi
		grep -o 'constprobe.list:[0-9]*:' "$O/$side.err" |
		    cut -d: -f2 | sort -un > "$O/$side.bad"
		[ -s "$O/$side.bad" ] || { cat "$O/$side.err" >&2; return 1; }
		awk 'NR == FNR { bad[$1] = 1; next } !(FNR in bad)' \
		    "$O/$side.bad" "$O/$side.list" > "$O/$side.list.new"
		mv "$O/$side.list.new" "$O/$side.list"
	done
	cat "$O/$side.err" >&2
	return 1
}
build darwin clang19 -target arm64-apple-macos11 -isysroot $SDK
build fbsd cc

# The table is in __DATA,__const (Mach-O) or .rodata (ELF): 48-byte entries,
# 40 bytes of name then a little-endian u64.
dump() {
	llvm-objdump19 -s --section="$2" "$1" | awk '
	    function hexval(c) { return index("0123456789abcdef", substr(c, 1, 1)) * 16 - 16 + index("0123456789abcdef", substr(c, 2, 1)) - 1 }
	    /^ [0-9a-f]+ / { for (i = 2; i <= 5; i++) hex = hex $i }
	    END {
		for (o = 0; o + 96 <= length(hex); o += 96) {
			name = ""
			for (i = 0; i < 40; i++) {
				c = substr(hex, o + 1 + 2 * i, 2)
				if (c == "00") break
				name = name sprintf("%c", hexval(c))
			}
			if (name == "") break
			v = ""
			for (i = 7; i >= 0; i--)
				v = v substr(hex, o + 81 + 2 * i, 2)
			sub(/^0+/, "", v)
			gsub(/ /, "_", name)
			printf "%s 0x%s\n", name, (v == "" ? "0" : v)
		}
	    }'
}
dump "$O/darwin.o" __const | sort > "$O/darwin.txt"
dump "$O/fbsd.o" .rodata | sort > "$O/fbsd.txt"
join -a1 -a2 -e - -o 0,1.2,2.2 "$O/darwin.txt" "$O/fbsd.txt"
