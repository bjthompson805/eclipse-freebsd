# The kernel's compiler. Sourced by kbuild.sh, drmkbuild.sh, modbuild.sh,
# install-kernel.sh and tools/pkg/base.sh after tools/env.sh.
#
# Only clang $KERNEL_CLANG is known to make a kernel that works. With clang 21
# (FreeBSD 15.2's cc) the SMC does not start and the Mac freezes within
# minutes; the cause is not known yet. So the base cc is used when it is that
# version, and the llvm$KERNEL_CLANG package when it is not.
#
# To try another one: KERNEL_CLANG=21 (with CROSS_TOOLCHAIN=llvm21, or without
# it when that is the base cc's version) and an OBJ of its own. Install such a
# kernel with INSTKERNNAME and nextboot(8), not as the default.

KERNEL_CLANG=${KERNEL_CLANG:-19}

clang_major()
{
	"$1" --version 2> /dev/null | sed -n 's/.*clang version \([0-9]*\).*/\1/p' | head -1
}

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
