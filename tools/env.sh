# Shared settings for Eclipse FreeBSD's scripts. Each script sets ROOT (the
# repository's top directory) and sources this file:
#
#	ROOT=$(cd "$(dirname "$0")/.." && pwd)	# as many ".." as it is deep
#	. "$ROOT/tools/env.sh"
#
# Private or machine-specific values (the Mac's address, Wi-Fi settings) go
# in $ROOT/local.env, which git ignores; see local.env.example.

: "${ROOT:?ROOT must be set before sourcing tools/env.sh}"
[ -f "$ROOT/local.env" ] && . "$ROOT/local.env"

# Sources in this repository.
SRC=$ROOT/freebsd/src
DRM=$ROOT/freebsd/drm-kmod
PORTS_OVERLAY=$ROOT/freebsd/ports
M1N1=$ROOT/boot/m1n1
UBOOT=$ROOT/boot/u-boot
MESA=$ROOT/graphics/mesa
DARLING=$ROOT/darwin/darling

# Everything scripts build or download goes under $OBJ (default: obj/ in
# the repository, which git ignores).
OBJ=${OBJ:-$ROOT/obj}
LOGS=$OBJ/logs
DL=${DL:-$ROOT/dl}

# Mesa: the FreeBSD-native build whose host tools (mesa_clc, vtn_bindgen2,
# asahi_clc, air2nir) the Darwin cross builds reuse, and the Python venv
# with mako for Mesa's generators.
MESA_HOST=$OBJ/mesa-host
MESA_VENV=$OBJ/mesa-venv

# Darwin: Darling's build, the Mach-O host libraries (build-native-libs.sh),
# the Darling root programs run from, and Darling's SDK.
DARLING_BUILD=$OBJ/darling
NATIVE_MACHO=$OBJ/native-macho
NATIVE_STAGE=$NATIVE_MACHO/stage
DARLING_ROOT=${DARLING_ROOT:-/compat/darling}
DARLING_SDK=$DARLING/Developer/Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk

# The kernel: GENERIC-MACH is GENERIC (4 KiB pages) plus the hooks the
# Darwin layer needs. buildkernel puts it in $KOBJ.
KERNCONF=${KERNCONF:-GENERIC-MACH}
KOBJ=$OBJ$SRC/arm64.aarch64/sys/$KERNCONF
KERNEL_FILE=$KOBJ/kernel
# drm-kmod's modules for that kernel.
DRMOBJ=$OBJ/drm-kmod
[ "$KERNCONF" = GENERIC-MACH ] || DRMOBJ=$OBJ/drm-kmod-$KERNCONF

# The hypervisor and proxy workflow (tools/hv): the FAT boot tree, the RAM
# root and FreeBSD's distribution files live in $HV.
HV=$OBJ/hv
M1N1DEVICE=${M1N1DEVICE:-/dev/cuaU0}
PROXY=$M1N1/proxyclient
VENV=$OBJ/venv
PY=$VENV/bin/python

# The Mac on the network (for scripts that check a boot over SSH).
MAC_USER=${MAC_USER:-$USER}

# Base clang and lld stand in for an aarch64-none-elf toolchain.
TOOLCHAIN_BIN=$ROOT/tools/toolchain/bin
TOOLCHAIN_INCLUDE=$ROOT/tools/toolchain/include

ECLIPSE_ROOT=$ROOT
export M1N1DEVICE ECLIPSE_ROOT KERNEL_FILE
mkdir -p "$LOGS"
