#!/bin/sh
# Prepare a FreeBSD machine to build Eclipse FreeBSD and to drive the Mac
# through m1n1's USB proxy. Run as your user; it uses sudo for packages.
#
# The same steps work on the Mac itself once FreeBSD runs there. On a
# separate host the proxy needs umodem(4) and membership in "dialer".
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
. "$ROOT/tools/env.sh"

# Build tools. dtc from ports: base dtc cannot parse the J815 device tree.
# (py312: the version python3 is; fonttools for Darling's Helvetica Neue, jq
# for tools/pkg.)
sudo pkg install -y git gmake python3 dtc rustup-init cmake ninja meson jq \
    pkgconf bison flex llvm19 py312-mako py312-pyyaml py312-packaging \
    py312-fonttools \
    spirv-tools spirv-llvm-translator-llvm19 glslang libclc-llvm19 \
    wayland wayland-protocols libdrm u-boot-tools

# m1n1's Rust part needs a bare-metal target that pkg's rust lacks.
if [ ! -x "$HOME/.cargo/bin/rustup" ]; then
	rustup-init --profile minimal --default-toolchain stable --no-modify-path -y
fi
"$HOME/.cargo/bin/rustup" target add aarch64-unknown-none-softfloat

# Python for m1n1's proxy client.
if [ ! -x "$PY" ]; then
	python3 -m venv "$VENV"
	"$PY" -m pip install -q pyserial construct asn1
fi

# The proxy shows up as /dev/cuaU0 (proxy) and /dev/cuaU1 (HV console).
# NO_PROXY=1 skips this, for example when building on the Mac itself.
if [ "${NO_PROXY:-0}" != 1 ]; then
	sudo kldload -n umodem
	sudo sysrc -q kld_list+=umodem > /dev/null
	id -Gn | grep -qw dialer || {
		sudo pw groupmod dialer -m "$USER"
		echo "Added $USER to dialer: log out and back in for the proxy device."
	}
fi
echo "Host ready. Build output goes to $OBJ."
