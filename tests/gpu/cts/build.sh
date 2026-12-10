#!/bin/sh
# Stage the cross-built deqp-vk, its data, case lists, libraries and runner
# as obj/cts-stage/cts.tar for the guest to unpack into zroot/cts.
# CTS_SRC: a VK-GL-CTS checkout (Khronos), cross-built into $OBJ/cts/build.
set -eu
cd "$(dirname "$0")/../../.."
ROOT=$PWD
. "$ROOT/tools/env.sh"
workspace=$ROOT
cts=${CTS_SRC:?set CTS_SRC to a VK-GL-CTS checkout}
build=$OBJ/cts/build/external/vulkancts/modules/vulkan
world=${WORLD:-$OBJ/world}
sysroot=${MESA_TARGET:-$OBJ/mesa-cross}/sysroot/usr/local/lib
stage=$(mktemp -d)
trap 'rm -rf "$stage"' EXIT
mkdir -p "$stage/lib" "$stage/bin" "$stage/mustpass"
install -s -m 755 "$build/deqp-vk" "$stage/deqp-vk"
cp -R "$cts/external/vulkancts/data" "$stage/data"
for list in ${CTS_LISTS:-mesh-shader}; do
	cp "$cts/external/vulkancts/mustpass/main/vk-default/$list.txt" "$stage/mustpass/"
done
for lib in libexecinfo.so.1 librt.so.1 libdl.so.1; do
	path=$world/lib/$lib
	[ -f "$path" ] || path=$world/usr/lib/$lib
	install -m 644 "$path" "$stage/lib/"
done
for lib in libwayland-client.so.0 libwayland-server.so.0 libwayland-egl.so.1 \
    libwayland-cursor.so.0 libffi.so.8 libepoll-shim.so.0; do
	[ -f "$sysroot/$lib" ] && install -m 644 "$sysroot/$lib" "$stage/lib/"
done
for tool in split timeout touch; do
	install -m 755 "$world/usr/bin/$tool" "$stage/bin/"
done
for binary in "$stage/deqp-vk" "$stage"/lib/* "$stage"/bin/*; do
	for library in $(readelf -d "$binary" | sed -n 's/.*NEEDED.*\[\(.*\)\]/\1/p'); do
		[ -f "$stage/lib/$library" ] || [ -f "$world/lib/$library" ] ||
		    [ -f "$world/usr/lib/$library" ] ||
		    [ -f "$HV/mfs/root/vkstore-libs/$library" ] || {
			echo "Missing $library required by $binary" >&2
			exit 1
		}
	done
done
install -m 755 tests/gpu/cts/cts-run.sh "$stage/cts-run.sh"
mkdir -p "$OBJ/cts-stage"
tar -cf "$OBJ/cts-stage/cts.tar" --uid 0 --gid 0 -C "$stage" .
ls -la "$OBJ/cts-stage/cts.tar"
