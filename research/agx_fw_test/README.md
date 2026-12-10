# M5 GPU firmware comparison

A bring-up check from when the GPU firmware interface was being written:
it regenerates the firmware queue headers from Aurora Silicon's Rust
encoders (research/agx_graph) and checks the FreeBSD driver's
`apple_agx_fw.c` and `apple_agx_render.c` against them, including against a
render captured from the Linux driver (`render-capture1.txt`).

`sh research/agx_fw_test/run.sh` needs Aurora Silicon's Linux tree at commit [`b4cd7b3e15f427f5bb187b24e0a218677ef74794`](https://github.com/aurora-silicon/linux/commit/b4cd7b3e15f427f5bb187b24e0a218677ef74794) from `integration/aurora`, the one the driver was compared against. It is the only outside source this check uses, and nothing else in the repository needs it. From the repository root:

```sh
git init obj/ref/aurora/linux-b4cd7b3
git -C obj/ref/aurora/linux-b4cd7b3 fetch --depth=1 https://github.com/aurora-silicon/linux.git b4cd7b3e15f427f5bb187b24e0a218677ef74794
git -C obj/ref/aurora/linux-b4cd7b3 checkout --detach FETCH_HEAD
sh research/agx_fw_test/run.sh
```

The FreeBSD driver comes from `freebsd/src/sys/arm64/apple` and the DRM UAPI
headers from `graphics/mesa/include/drm-uapi`.
