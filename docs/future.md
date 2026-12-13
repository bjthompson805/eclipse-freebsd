# Future

What is still open, gathered from the bring-up notes. Nothing here blocks
daily use of the reference Mac.

## Hardware

- **Ambient light sensor**: no driver.
- **Suspend and resume**: not started.
- **External displays**: the display driver's external-display path is a
  stub.
- **Microphones**: the headset microphone path exists in `cs42l84`; routing,
  bias and gain were never verified, and the built-in microphones were not
  looked at.
- **Display, exiting Hyprland**: exiting used to leave a black screen after
  a fault in the display DART. The workaround (drm-kmod keeps a dumb
  buffer's memory and mapping when it is freed) leaks about 140 MB per
  Hyprland exit until reboot; reusing those buffers would remove the leak.
  The cause of the fault on the neighbouring buffer is not known.
- **`m1n1`'s debug-only changes**: a few hypervisor commits are marked as
  debugging (`XXX`, `M5 debug`) and should be dropped before anything is
  offered upstream.

## GPU

The Vulkan CTS groups not yet run on the M5 are the large ones (`api`,
`binding-model`, `transform-feedback`, `fragment-shading-rate`,
`synchronization` and `synchronization2`, `renderpasses`, `robustness`,
`spirv-assembly`, `ycbcr`, `subgroups`, `wsi`,
`fragment-shading-barycentric`, `sparse-resources`, `query-pool`,
`memory-model`), the `pipeline`, `shader-object` and `image` directories,
and the smaller `tessellation`, `geometry`, `descriptor-indexing`, `memory`,
`reconvergence`, `protected-memory`, `drm-format-modifiers`, `graphicsfuzz`,
`imageless-framebuffer`, `device-group` and `info`. The `compute` group ran
70 of 122 chunks with no failures, then the GPU hung in the cooperative
matrix chunk (`compute.shader_object_binary.cooperative_matrix.*`); resume
there. `tests/gpu/cts` stages and triages runs.

Driver gaps:

- **Ray queries**: `agxdrm` refuses the ray-query stack and intersection
  tables in render programs.
- **Compute samplers**: compute commands with samplers are refused.
- **Compute pool fit**: the compute plan is not checked against the queue's
  pool as Aurora's driver does, so an oversized dispatch could hang the GPU
  instead of being refused.
- **Timestamps** are host times around each command; per-stage profiling
  needs the firmware's own stamps.
- **Two cull distances** cull everything (`gl_CullDistance` CTS failures):
  the shared AGX cull-distance path, not yet root-caused.
- Aurora's PR #650 fixes the same M5 task-payload stride bug as this
  tree's own fix; reconcile if it merges.
- GTK's Vulkan renderer once lost the GPU device (a `VM_BIND` timeout, then
  a hang). The desktop shell used GTK's GL renderer since; check whether it
  still happens.

## Darwin layer

For World of Warcraft, next after the intro cinematic: get to the login
screen and see what it needs. Known gaps on the way:

- Metal: function constants (compiled as 0, and not reflected),
  `supportsDepth24Stencil8PixelFormat`, compute pipeline reflection, and an
  `image_write` gap in two shader-corpus kernels.
- Mesa's on-disk shader cache needs zstd or zlib in the Darwin build (Indium
  has its own cache meanwhile).
- Darling's securityd leaves its notification-ring members unset when the
  ring cannot be opened; `rc.d/darwin` creates the directories so it opens,
  but initializing the members would turn the next such failure into an
  error instead of stray writes.

Kernel and system-call work, as programs need it:

- `posix_spawn`, more of `getattrlist` and `proc_info`.
- `EVFILT_VM`, `EVFILT_SOCK`, `EVFILT_MEMORYSTATUS` and `EVFILT_EXCEPT`;
  for workloops, QoS overrides, turnstiles and `NOTE_WL_SYNC_IPC`.
- Turnstile priority inheritance for psynch and ulock.
- `task_suspend` and `task_resume`; debug registers; `EXC_CRASH` and
  corpse notifications; `clock_sleep_trap` and clock alarms.
- `mach.ko` leaks about two pages and two kalloc blocks per unload.
- Real ICU data (Apple's, or built from ICU's source) instead of the ICU
  78.1 stand-in.
- The Apple root (arm64e): `darwin.ko` runs arm64e programs (FreeBSD's
  per-process PAC keys, Top Byte Ignore for Darwin processes), and Apple's
  real dyld with the macOS 27.2.1 shared cache, in a shared region
  (`darwin_shared_region.c`), runs Apple's `/bin/echo`,
  `uname`, `date`, `ls` and `find` in a chroot at `/compat/apple` (Mach
  vouchers are in `mach.ko`'s `mach_voucher.c`; `getattrlistbulk`, which
  Libc's fts uses, is `bulktest`'s). CoreFoundation programs (`sw_vers`,
  `plutil`) run too: libdispatch has the kevent workqueue and workloops
  (`darwin_kqwl.c`, `kevent_id`, `kqwltest`) on a kernel with the
  `EVFILT_DARWINKQ` filter slot (`sys/event.h`), and the thread entry
  points arm64e libpthread registers have their PAC stripped. They still
  log xzm's deferred reclamation buffer (MIG 16081) and libdispatch's
  `EVFILT_MEMORYSTATUS` refusal. Apple's launchd boots in its jail and
  starts services, but `xpcproxy` finds no bootstrap port ("Invalid
  bootstrap port"), `memorystatus_control` (440) is missing, and
  `init_featureflags` overflows its stack in CarbonCore. Toward Safari:
  those, Foundation and HTTPS, `map_with_linking_np` (550), Sandbox's
  `__mac_syscall`s, the newer `mach_vm` routines (4820 and up), and
  memory-entry objects in `mach_vm_map`.
- The generated `mach_vm` MIG stubs (protect, inherit, remap,
  make_memory_entry) declare `vm_prot_t`/`vm_inherit_t` fields with FreeBSD's
  one-byte types, where Darwin's are `int`: those requests from Darwin don't
  match their size checks.

## The system

- **The partition index** in U-Boot's boot command is the reference Mac's
  (3). `boot/mkimage.sh` could take it from `TARGET_UUID`.
- **One install from scratch** on a second Mac, following
  [install.md](install.md), to prove the generalized scripts.
- **Mesa**: the reference Mac runs this tree's GBM, Gallium and Vulkan with
  the packaged EGL and GLX; `graphics/install-mesa.sh` installs the whole
  set from one build, which has not been run there.
- **Other M5 and M4 Macs**: see [porting.md](porting.md).
