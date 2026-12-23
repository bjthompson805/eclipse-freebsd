#!/bin/sh
# Log every DRM ioctl that returns an error (kernel-wide, no pid): time, process, command, error.
exec sudo -n dtrace -q -o /tmp/drmerr.log -n '
fbt::drm_ioctl:entry { self->cmd = arg1; }
fbt::drm_ioctl:return /self->cmd && arg1 != 0/ { printf("%Y %s cmd %x err %d\n", walltimestamp, execname, self->cmd, (int)arg1); }
fbt::drm_ioctl:return { self->cmd = 0; }
fbt::agx_ioctl_submit:return /arg1 != 0/ { printf("%Y %s agx_ioctl_submit err %d\n", walltimestamp, execname, (int)arg1); }'
