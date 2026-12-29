# The kernel's compiler. Sourced by kbuild.sh, drmkbuild.sh, modbuild.sh,
# install-kernel.sh and tools/pkg/base.sh after tools/env.sh.
#
# Kernels from the versions in KNOWN_CLANG start and run: 19 (FreeBSD 15.1's
# cc) and 21 (15.2's, with -fwrapv-pointer: sys/conf/kern.mk). The base cc is
# used if it is one of them, and the llvm19 package if it is not.
#
# To try another one: KERNEL_CLANG=22 (with CROSS_TOOLCHAIN=llvm22, or without
# it when that is the base cc's version) and an OBJ of its own. Install such a
# kernel with INSTKERNNAME and nextboot(8), not as the default, and look for
# "battery at" in dmesg: the SMC is what did not start with a bad one.

KNOWN_CLANG="19 21"

clang_major()
{
	"$1" --version 2> /dev/null | sed -n 's/.*clang version \([0-9]*\).*/\1/p' | head -1
}

if [ -z "${KERNEL_CLANG:-}" ]; then
	KERNEL_CLANG=19
	for v in $KNOWN_CLANG; do
		[ "$(clang_major /usr/bin/cc)" != "$v" ] || KERNEL_CLANG=$v
	done
	case ${CROSS_TOOLCHAIN:-} in
	llvm*) for v in $KNOWN_CLANG; do
		[ "$CROSS_TOOLCHAIN" != "llvm$v" ] || KERNEL_CLANG=$v
	done ;;
	esac
fi
if [ -z "${CROSS_TOOLCHAIN:-}" ] && [ "$(clang_major /usr/bin/cc)" != "$KERNEL_CLANG" ]; then
	[ -f "/usr/local/share/toolchains/llvm$KERNEL_CLANG.mk" ] || {
		echo "The kernel needs clang $KERNEL_CLANG; this system's cc is clang $(clang_major /usr/bin/cc)." >&2
		echo "Install it: pkg install llvm$KERNEL_CLANG" >&2
		exit 1
	}
	CROSS_TOOLCHAIN=llvm$KERNEL_CLANG
fi
if [ -n "${CROSS_TOOLCHAIN:-}" ]; then
	export CROSS_TOOLCHAIN
	cc=$(sed -n 's/^XCC=[[:space:]]*//p' "/usr/local/share/toolchains/$CROSS_TOOLCHAIN.mk" 2> /dev/null) || :
	[ "$(clang_major "${cc:-/nonexistent}")" = "$KERNEL_CLANG" ] || {
		echo "CROSS_TOOLCHAIN=$CROSS_TOOLCHAIN is not clang $KERNEL_CLANG (see tools/build/compiler.sh)." >&2
		exit 1
	}
fi

# The clang that made the kernel in $KOBJ; empty if there is none.
kernel_clang()
{
	[ -f "$KERNEL_FILE" ] || return 0
	strings -a "$KERNEL_FILE" | sed -n 's/.*clang version \([0-9]*\).*/\1/p' | head -1
}

# make does not notice a change of compiler: it would keep the old objects.
check_kernel_clang()
{
	local have

	have=$(cat "$KOBJ/.clang" 2> /dev/null) || have=$(kernel_clang)
	[ -z "$have" ] || [ "$have" = "$KERNEL_CLANG" ] || {
		echo "$KOBJ was built with clang $have, not $KERNEL_CLANG." >&2
		echo "Use another OBJ (OBJ=$ROOT/obj/clang$KERNEL_CLANG), or remove that directory and $OBJ/drm-kmod." >&2
		exit 1
	}
}
