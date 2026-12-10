#!/bin/sh
# Regenerate apple_agx_queue.h from Aurora's Rust encoders and check apple_agx_fw.c against it.
set -e
D=$(cd "$(dirname "$0")" && pwd)
A=$D/../../freebsd/src/sys/arm64/apple
MESA=$D/../../graphics/mesa
REF=$D/../../obj/ref/aurora/linux-b4cd7b3
if [ ! -f "$REF/drivers/gpu/drm/asahi/g17/fw/mod.rs" ]; then
	echo "Missing Aurora reference sources at $REF." >&2
	echo "Check out https://github.com/aurora-silicon/linux.git at b4cd7b3e15f427f5bb187b24e0a218677ef74794 there (see research/agx_fw_test/README.md)." >&2
	exit 1
fi
(
	cd "$D/../agx_graph"
	mkdir -p out
	cargo build -q --release --bin agx_compute
	./target/release/agx_compute "$A/apple_agx_queue.h"
	./target/release/agx_compute "$A/apple_agx_queue2.h" --second-queue
	./target/release/agx_compute "$A/apple_agx_render_install.h" --render-install
	cc -std=c11 -Wall -Wextra -I"$MESA/include/drm-uapi" -o out/capture capture.c
	./out/capture ../agx_fw_test/render-capture1.txt > out/render-capture1.txt
	./target/release/agx_compute out/render_pair.h --render-pair out/render-capture1.txt
)
cc -std=c11 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -I"$A" -o "$D/test" "$D/test.c" "$A/apple_agx_fw.c"
"$D/test"
cc -std=c11 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -I"$A" \
	-I"$D/../agx_graph/out" -o "$D/render_test" "$D/render_test.c" "$A/apple_agx_render.c" "$A/apple_agx_fw.c"
"$D/render_test"
