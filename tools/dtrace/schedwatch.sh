#!/bin/sh
# Every 5 s: DRM scheduler jobs created / scheduled / finished and agxdrm submits (kernel-wide, no pid).
exec sudo -n dtrace -q -o /tmp/sched.log -n '
BEGIN { t0 = walltimestamp; }
fbt::drm_sched_fence_init:entry { @c["created"] = count(); }
fbt::drm_sched_fence_scheduled:entry { @c["scheduled"] = count(); }
fbt::drm_sched_fence_finished:entry { @c["finished"] = count(); }
fbt::drm_sched_job_add_syncobj_dependency:entry { @c["syncobj_deps"] = count(); }
fbt::agx_ioctl_submit:entry { @c["submit_ioctls"] = count(); }
fbt::agx_job_render_done:entry { @c["render_done"] = count(); }
tick-5s { printf("%Y\n", walltimestamp); printa("  %-14s %@d\n", @c); }'
