#!/bin/sh
# Build the arm64 Vulkan samples and stage them, with a cross-built
# Honeykrisp ICD, in the hypervisor RAM root ($HV/mfs/root). From the
# bring-up, when the GPU was tested under the hypervisor before the system
# ran on the SSD: MESA_TARGET is a cross build of graphics/mesa with its
# package sysroot (FreeBSD's aarch64 packages extracted into sysroot/).
set -eu
cd "$(dirname "$0")/../../.."
ROOT=$PWD
. "$ROOT/tools/env.sh"
workspace="$ROOT"
mesa="$MESA"
target="${MESA_TARGET:-$OBJ/mesa-cross}"
base="${FREEBSD_SYSROOT:-$OBJ$SRC/arm64.aarch64/tmp}"
pkg_lib="$target/sysroot/usr/local/lib"
icd="$target/build/src/asahi/vulkan/libvulkan_asahi.so"
dest="$HV/mfs/root/vkstore-libs"

glslangValidator -V --target-env vulkan1.2 --vn store_spv \
	tests/gpu/agx_vk_test/store.comp -o "$target/store_spv.h"
cc -target aarch64-unknown-freebsd15.1 --sysroot="$base" -O2 -Wall -Wextra \
	-Werror -I"$target" -I"$mesa/include" -L"$pkg_lib" \
	-Wl,-rpath-link,"$pkg_lib" -o "$target/vkstore" tests/gpu/agx_vk_test/vkstore.c -lvulkan
glslangValidator -V --target-env vulkan1.2 --vn tri_vert \
	tests/gpu/agx_vk_test/tri.vert -o "$target/tri_vert.h"
glslangValidator -V --target-env vulkan1.2 --vn tri_frag \
	tests/gpu/agx_vk_test/tri.frag -o "$target/tri_frag.h"
cc -target aarch64-unknown-freebsd15.1 --sysroot="$base" -O2 -Wall -Wextra \
	-Werror -I"$target" -I"$mesa/include" -L"$pkg_lib" \
	-Wl,-rpath-link,"$pkg_lib" -o "$target/vkdraw" tests/gpu/agx_vk_test/vkdraw.c -lvulkan
glslangValidator -V --target-env spirv1.4 --vn tri_mesh \
	tests/gpu/agx_vk_test/tri.mesh -o "$target/tri_mesh.h"
cc -target aarch64-unknown-freebsd15.1 --sysroot="$base" -O2 -Wall -Wextra \
	-Werror -DMESH -I"$target" -I"$mesa/include" -L"$pkg_lib" \
	-Wl,-rpath-link,"$pkg_lib" -o "$target/vkmesh" tests/gpu/agx_vk_test/vkdraw.c -lvulkan
for v in "cull2read -DCULL2=1.0 -DREADCULL" "linvec2 -DLINVEC2" "smoothvec2 -DSMOOTHVEC2" "linsplit -DLINSPLIT"; do
	set -- $v
	name=$1; shift
	mkdir -p "$target/v$name"
	glslangValidator -V --target-env vulkan1.2 "$@" --vn tri_vert \
		tests/gpu/agx_vk_test/tri.vert -o "$target/v$name/tri_vert.h" >/dev/null
	glslangValidator -V --target-env vulkan1.2 "$@" --vn tri_frag \
		tests/gpu/agx_vk_test/tri.frag -o "$target/v$name/tri_frag.h" >/dev/null
	cc -target aarch64-unknown-freebsd15.1 --sysroot="$base" -O2 -Wall -Wextra \
		-Werror -I"$target/v$name" -I"$target" -I"$mesa/include" -L"$pkg_lib" \
		-Wl,-rpath-link,"$pkg_lib" -o "$target/vkdraw-$name" tests/gpu/agx_vk_test/vkdraw.c -lvulkan
	install -m 755 "$target/vkdraw-$name" "$HV/mfs/root/"
done
for v in "cull1pos -DCULL1=1.0" "cull2pos -DCULL2=1.0" "cull2mix1 -DCULL2=1.0 -DMIX1" \
    "cull2mix0 -DCULL2=1.0 -DMIX0"; do
	set -- $v
	name=$1; shift
	set -- "$name" "$*"
	mkdir -p "$target/v$1"
	glslangValidator -V --target-env vulkan1.2 $2 --vn tri_vert \
		tests/gpu/agx_vk_test/tri.vert -o "$target/v$1/tri_vert.h" >/dev/null
	cc -target aarch64-unknown-freebsd15.1 --sysroot="$base" -O2 -Wall -Wextra \
		-Werror -I"$target/v$1" -I"$target" -I"$mesa/include" -L"$pkg_lib" \
		-Wl,-rpath-link,"$pkg_lib" -o "$target/vkdraw-$1" tests/gpu/agx_vk_test/vkdraw.c -lvulkan
	install -m 755 "$target/vkdraw-$1" "$HV/mfs/root/"
done
for v in "cullpos -DCULL=1.0" "cullneg -DCULL=-1.0" "cullmix -DCULL=-1.0 -DCULL0V0=1.0" \
    "cull2pos -DCULL=1.0 -DCULL2=1.0"; do
	set -- $v
	name=$1; shift
	mkdir -p "$target/$name"
	glslangValidator -V --target-env spirv1.4 "$@" --vn tri_mesh \
		tests/gpu/agx_vk_test/tri.mesh -o "$target/$name/tri_mesh.h" >/dev/null
	cc -target aarch64-unknown-freebsd15.1 --sysroot="$base" -O2 -Wall -Wextra \
		-Werror -DMESH -I"$target/$name" -I"$target" -I"$mesa/include" -L"$pkg_lib" \
		-Wl,-rpath-link,"$pkg_lib" -o "$target/vkmesh-$name" tests/gpu/agx_vk_test/vkdraw.c -lvulkan
	install -m 755 "$target/vkmesh-$name" "$HV/mfs/root/"
done
glslangValidator -V --target-env spirv1.4 --vn tri_task \
	tests/gpu/agx_vk_test/tri.task -o "$target/tri_task.h"
glslangValidator -V --target-env spirv1.4 -DTASK --vn tri_task_mesh \
	tests/gpu/agx_vk_test/tri.mesh -o "$target/tri_task_mesh.h"
cc -target aarch64-unknown-freebsd15.1 --sysroot="$base" -O2 -Wall -Wextra \
	-Werror -DMESH -DTASK -I"$target" -I"$mesa/include" -L"$pkg_lib" \
	-Wl,-rpath-link,"$pkg_lib" -o "$target/vktask" tests/gpu/agx_vk_test/vkdraw.c -lvulkan
glslangValidator -V --target-env spirv1.4 --vn grid_task \
	tests/gpu/agx_vk_test/grid.task -o "$target/grid_task.h"
glslangValidator -V --target-env spirv1.4 --vn grid_mesh \
	tests/gpu/agx_vk_test/grid.mesh -o "$target/grid_mesh.h"
cc -target aarch64-unknown-freebsd15.1 --sysroot="$base" -O2 -Wall -Wextra \
	-Werror -DMESH -DTASK -DGRID -I"$target" -I"$mesa/include" -L"$pkg_lib" \
	-Wl,-rpath-link,"$pkg_lib" -o "$target/vktaskgrid" tests/gpu/agx_vk_test/vkdraw.c -lvulkan
# Diagnostic variants: no payload check; a 4-key payload.
for v in "first -DMASK=1" "mid -DMASK=2" "end -DMASK=4" "k2048 -DKEYS=2048" \
    "k1024 -DKEYS=1024" "k512 -DKEYS=512" "sparse -DSPARSE"; do
	set -- $v
	mkdir -p "$target/$1"
	glslangValidator -V --target-env spirv1.4 $2 --vn grid_task \
		tests/gpu/agx_vk_test/grid.task -o "$target/$1/grid_task.h"
	glslangValidator -V --target-env spirv1.4 $2 --vn grid_mesh \
		tests/gpu/agx_vk_test/grid.mesh -o "$target/$1/grid_mesh.h"
	cc -target aarch64-unknown-freebsd15.1 --sysroot="$base" -O2 -Wall -Wextra \
		-Werror -DMESH -DTASK -DGRID -I"$target/$1" -I"$target" -I"$mesa/include" \
		-L"$pkg_lib" -Wl,-rpath-link,"$pkg_lib" -o "$target/vktaskgrid-$1" \
		tests/gpu/agx_vk_test/vkdraw.c -lvulkan
	install -m 755 "$target/vktaskgrid-$1" "$HV/mfs/root/"
done
glslangValidator -V --target-env vulkan1.2 --vn quad_vert \
	tests/gpu/agx_vk_test/quad.vert -o "$target/quad_vert.h"
glslangValidator -V --target-env vulkan1.2 -DLAYERED --vn quad_layered_vert \
	tests/gpu/agx_vk_test/quad.vert -o "$target/quad_layered_vert.h"
glslangValidator -V --target-env vulkan1.2 --vn quad_frag \
	tests/gpu/agx_vk_test/quad.frag -o "$target/quad_frag.h"
cc -target aarch64-unknown-freebsd15.1 --sysroot="$base" -O2 -Wall -Wextra \
	-Werror -I"$target" -I"$mesa/include" -L"$pkg_lib" \
	-Wl,-rpath-link,"$pkg_lib" -o "$target/vkdepth" tests/gpu/agx_vk_test/vkdepth.c -lvulkan

mkdir -p "$dest"
install -s -m 755 "$icd" "$dest/"
for lib in libdrm.so.2 libexpat.so.1 libvulkan.so.1; do
	install -m 644 "$pkg_lib/$lib" "$dest/$lib"
done
for lib in libz.so.6 libc++.so.1 libcxxrt.so.1 libgcc_s.so.1; do
	path="$base/lib/$lib"
	[ -f "$path" ] || path="$base/usr/lib/$lib"
	install -m 644 "$path" "$dest/$lib"
done
cat > "$dest/hk.json" <<'JSON'
{"file_format_version":"1.0.0","ICD":{"library_path":"./libvulkan_asahi.so","api_version":"1.4.0"}}
JSON
install -m 755 "$target/vkstore" "$HV/mfs/root/vkstore"
install -m 755 "$target/vkdraw" "$HV/mfs/root/vkdraw"
install -m 755 "$target/vkmesh" "$HV/mfs/root/vkmesh"
install -m 755 "$target/vktask" "$HV/mfs/root/vktask"
install -m 755 "$target/vktaskgrid" "$HV/mfs/root/vktaskgrid"
install -m 755 "$target/vkdepth" "$HV/mfs/root/vkdepth"
