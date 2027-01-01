.PATH: ${SRCTOP}/sys/compat/darwin

KMOD=	darwin
SRCS=	darwin_adt.c \
	darwin_apfs.c \
	darwin_apple.c \
	darwin_coalition.c \
	darwin_commpage.c \
	darwin_credman.c \
	darwin_cs.c \
	darwin_file.c \
	darwin_fsevents.c \
	darwin_getattr.c \
	darwin_iokit.c \
	darwin_hid.c \
	darwin_hidevent.c \
	darwin_timesync.c \
	darwin_bluetooth.c \
	darwin_bootpolicy.c \
	darwin_keystore.c \
	darwin_diskimage.c \
	darwin_lifs.c \
	darwin_smc.c \
	darwin_watchdog.c \
	darwin_pvgpu.c \
	darwin_pvvideo.c \
	darwin_fairplay.c \
	darwin_iosurface.c \
	darwin_iosevent.c \
	darwin_ifioctl.c \
	darwin_ioctl.c \
	darwin_kctl.c \
	darwin_kevent.c \
	darwin_kqwl.c \
	darwin_memstat.c \
	darwin_mount.c \
	darwin_necp.c \
	darwin_proc.c \
	darwin_procinfo.c \
	darwin_psem.c \
	darwin_psynch.c \
	darwin_psynch_glue.c \
	darwin_pthread.c \
	darwin_signal.c \
	darwin_route.c \
	darwin_setattr.c \
	darwin_shared_region.c \
	darwin_idle.c \
	darwin_socket.c \
	darwin_spawn.c \
	darwin_sysctl.c \
	darwin_sysvec.c \
	darwin_ulock.c \
	darwin_workq.c \
	darwin_xattr.c \
	imgact_macho.c \
	vnode_if.h

# Apple's libpthread kern_synch.c, kept close to its text: its %llx for
# uint64_t and unused counters are harmless on LP64.
CWARNFLAGS.darwin_psynch.c=	-Wno-format -Wno-unused-but-set-variable

.include <bsd.kmod.mk>
