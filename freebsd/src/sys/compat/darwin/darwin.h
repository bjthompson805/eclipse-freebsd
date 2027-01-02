/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Darwin (macOS) binary compatibility: shared declarations of darwin.ko.
 */

#ifndef _COMPAT_DARWIN_DARWIN_H_
#define	_COMPAT_DARWIN_DARWIN_H_

#include <sys/_uio.h>		/* enum uio_seg */
#include <sys/syslog.h>		/* darwin_log()'s LOG_INFO */
#include <sys/mach/mach_abstime.h>	/* Mach absolute time; no Mach types */

/*
 * One syscall table. Darwin puts BSD calls at x16 >= 0 and Mach traps at
 * x16 < 0; trap -n lives at DARWIN_MACH_BASE + n. Platform calls (x16 =
 * 0x80000000, operation in x3) have the last slot.
 */
#define	DARWIN_SYS_MAXSYSCALL	560
#define	DARWIN_MACH_MAXTRAP	128
#define	DARWIN_MACH_BASE	DARWIN_SYS_MAXSYSCALL
#define	DARWIN_SYS_PLATFORM	(DARWIN_MACH_BASE + DARWIN_MACH_MAXTRAP)
#define	DARWIN_SYS_SIZE		(DARWIN_SYS_PLATFORM + 1)
#define	DARWIN_PLATFORM_TRAP_NO	0x80000000UL

/* Every 64-bit Darwin process has a 4 GiB __PAGEZERO. */
#define	DARWIN_MINUSER		0x100000000UL

/* _COMM_PAGE64_BASE_ADDRESS on arm64 */
#define	DARWIN_COMMPAGE		0x0000000FFFFFC000UL
/* _COMM_PAGE64_RO_ADDRESS: the read-only commpage (layout version 1) */
#define	DARWIN_COMMPAGE_RO	0x0000000FFFFF4000UL

struct image_params;
struct proc;
struct thread;
struct vm_map;

extern struct sysentvec darwin_sysvec;
extern int darwin_debug;
extern int darwin_nodyld;
extern char darwin_darling_root[];

int	darwin_sysvec_init(void);
void	darwin_sysvec_fini(void);
int	darwin_errno(int error);
/* A Darwin errno with no FreeBSD counterpart, returned as is */
#define	DARWIN_ERRNO(e)		(0x10000 + (e))
#define	D_EBADEXEC		DARWIN_ERRNO(85)	/* bad executable */

/* darwin_socket.c */
int	darwin_socket(struct thread *, void *);
int	darwin_kev_ioctl(struct thread *td, int fd, u_long com, void *uaddr);
int	darwin_socketpair(struct thread *, void *);
int	darwin_bind(struct thread *, void *);
int	darwin_connect(struct thread *, void *);
int	darwin_connectx(struct thread *, void *);
/* darwin_socket.c: Darwin's EVFILT_SOCK in the kernel's EVFILT_DARWINSOCK */
extern bool darwin_sockfilt_ready;
void	darwin_sockfilt_init(void);
void	darwin_sockfilt_fini(void);
int	darwin_accept(struct thread *, void *);
int	darwin_getsockname(struct thread *, void *);
int	darwin_getpeername(struct thread *, void *);
int	darwin_sendto(struct thread *, void *);
int	darwin_recvfrom(struct thread *, void *);
int	darwin_sendmsg(struct thread *, void *);
int	darwin_recvmsg(struct thread *, void *);
int	darwin_setsockopt(struct thread *, void *);
int	darwin_getsockopt(struct thread *, void *);

/* darwin_file.c */
int	darwin_open(struct thread *, void *);
int	darwin_openat(struct thread *, void *);
int	darwin_stat64(struct thread *, void *);
int	darwin_lstat64(struct thread *, void *);
int	darwin_fstat64(struct thread *, void *);
int	darwin_fstatat64(struct thread *, void *);
int	darwin_mmap(struct thread *, void *);
int	darwin_mprotect(struct thread *, void *);
int	darwin_madvise(struct thread *, void *);
int	darwin_fcntl(struct thread *, void *);
int	darwin_gettimeofday(struct thread *, void *);
int	darwin_getrlimit(struct thread *, void *);
int	darwin_setrlimit(struct thread *, void *);
int	darwin_getentropy(struct thread *, void *);
int	darwin_pipe(struct thread *, void *);
int	darwin_csops(struct thread *, void *);
int	darwin_chmod_extended(struct thread *, void *);
int	darwin_fchmod_extended(struct thread *, void *);
int	darwin_csops_audittoken(struct thread *, void *);
int	darwin_mac_syscall(struct thread *, void *);
int	darwin_csrctl(struct thread *, void *);
int	darwin_gethostuuid(struct thread *, void *);
int	darwin_shm_open(struct thread *, void *);
int	darwin_shm_unlink(struct thread *, void *);
/* darwin_psem.c */
int	darwin_sem_open(struct thread *, void *);
int	darwin_sem_close(struct thread *, void *);
int	darwin_sem_unlink(struct thread *, void *);
int	darwin_sem_wait(struct thread *, void *);
int	darwin_sem_trywait(struct thread *, void *);
int	darwin_sem_post(struct thread *, void *);
bool	darwin_psem_busy(void);
int	darwin_fsgetpath(struct thread *, void *);
int	darwin_fsctl(struct thread *, void *);
int	darwin_guarded_open_np(struct thread *, void *);
int	darwin_guarded_close_np(struct thread *, void *);
int	darwin_change_fdguard_np(struct thread *, void *);
int	darwin_guarded_open_dprotected_np(struct thread *, void *);
int	darwin_open_dprotected_np(struct thread *, void *);
int	darwin_openat_dprotected_np(struct thread *, void *);
int	darwin_pthread_chdir(struct thread *, void *);
int	darwin_pthread_fchdir(struct thread *, void *);
int	darwin_guarded_write_np(struct thread *, void *);
int	darwin_guarded_pwrite_np(struct thread *, void *);
int	darwin_guarded_writev_np(struct thread *, void *);
int	darwin_ffsctl(struct thread *, void *);
int	darwin_getattrlistbulk(struct thread *, void *);
int	darwin_atfd(int fd);
uint32_t darwin_mntflags(uint64_t f);
char	*darwin_firmlink_path(struct thread *td, const char *path);
uint32_t darwin_mntflags_apple(uint32_t flags, const char *mntonname);
/* darwin_getattr.c: getattrlist */
int	darwin_getattrlist(struct thread *, void *);
int	darwin_fgetattrlist(struct thread *, void *);
int	darwin_getattrlistat(struct thread *, void *);
/* darwin_setattr.c: file flags and setattrlist */
uint32_t darwin_flags_out(u_long flags);
int	darwin_chflags(struct thread *, void *);
int	darwin_fchflags(struct thread *, void *);
int	darwin_setattrlist(struct thread *, void *);
int	darwin_fsetattrlist(struct thread *, void *);
int	darwin_setattrlistat(struct thread *, void *);
int	darwin_mremap_encrypted(struct thread *, void *);
int	darwin_statfs64(struct thread *, void *);
int	darwin_fstatfs64(struct thread *, void *);
int	darwin_getfsstat64(struct thread *, void *);
int	darwin_getdirentries64(struct thread *, void *);
int	darwin_fileport_makeport(struct thread *, void *);
int	darwin_fileport_makefd(struct thread *, void *);
int	darwin_faccessat(struct thread *, void *);
int	darwin_fchmodat(struct thread *, void *);
int	darwin_fchownat(struct thread *, void *);
int	darwin_linkat(struct thread *, void *);
int	darwin_unlinkat(struct thread *, void *);
int	darwin_readlinkat(struct thread *, void *);
int	darwin_symlinkat(struct thread *, void *);
int	darwin_mkdir(struct thread *, void *);
int	darwin_mkdirat(struct thread *, void *);
int	darwin_rename(struct thread *, void *);
int	darwin_renameat(struct thread *, void *);
int	darwin_renameatx_np(struct thread *, void *);
int	darwin_access_extended(struct thread *, void *);
struct mount;
uint64_t darwin_fileid(struct mount *, uint64_t);
void	darwin_fileid_prime(struct mount *);
bool	darwin_firmlink(struct thread *, struct mount *);
struct mount *darwin_firmlink_volume(struct thread *, struct mount *);
uint32_t darwin_dev_view(struct thread *, uint32_t);
/*
 * A device (a mount's f_fsid.val[0]) as Darwin is given it: st_dev,
 * getattrlist's DEVID and FSID, statfs's f_fsid.  A dev_t, which Darwin's
 * code takes to be positive (FSEvents: "FSEventsCopyUUIDForDevice(): failed
 * assertion 'dev > 0'", and the wallpaper extensions died of it); ZFS's
 * fsids are hashes, with the top bit set as often as not.  fsgetpath
 * matches a mount by the same.
 */
#define	DARWIN_DEV(d)	((int32_t)((uint32_t)(d) & 0x7fffffffU))

/* darwin_fsevents.c */
int	darwin_fsevents_init(void);
void	darwin_fsevents_fini(void);
bool	darwin_fsevents_busy(void);
bool	darwin_is_fsevents_fd(struct thread *td, int fd);
int	darwin_host_inotify(struct thread *td, int call, const void *uarg);
int	darwin_utimes(struct thread *, void *);
int	darwin_futimes(struct thread *, void *);
int	darwin_select(struct thread *, void *);
int	darwin_pathconf(struct thread *, void *);
int	darwin_fpathconf(struct thread *, void *);
int	darwin_stat64_extended(struct thread *, void *);
int	darwin_lstat64_extended(struct thread *, void *);
int	darwin_fstat64_extended(struct thread *, void *);
int	darwin_gettid(struct thread *, void *);
int	darwin_pselect(struct thread *, void *);

/* darwin_route.c */
int	darwin_sysctl_route(struct thread *, const int *, u_int, void *,
	    void *, void *);

/* darwin_xattr.c */
int	darwin_getxattr(struct thread *, void *);
int	darwin_fgetxattr(struct thread *, void *);
int	darwin_setxattr(struct thread *, void *);
int	darwin_fsetxattr(struct thread *, void *);
int	darwin_removexattr(struct thread *, void *);
int	darwin_fremovexattr(struct thread *, void *);
int	darwin_listxattr(struct thread *, void *);
int	darwin_flistxattr(struct thread *, void *);

/*
 * Darwin's LP64 struct timeval: tv_sec long, tv_usec int (__darwin_suseconds_t),
 * then 4 bytes of padding, which a caller can leave uninitialized.
 */
struct darwin_timeval {
	int64_t		tv_sec;
	int32_t		tv_usec;
	int32_t		tv_pad;
};
struct timeval;
int	darwin_timeval_in(const void *uaddr, struct timeval *tv);
void	darwin_timeval_out(const struct timeval *tv, struct darwin_timeval *dtv);

/* darwin_ioctl.c */
int	darwin_ioctl(struct thread *, void *);

/* darwin_pthread.c */
void	darwin_pthread_init(void);
void	darwin_pthread_fini(void);
void	darwin_pdata_exec(struct proc *p);
void	darwin_pdata_set_strings(struct proc *p, uint64_t addr, size_t len,
	    int argc);
int	darwin_pdata_strings(struct proc *p, uint64_t *addr, size_t *len,
	    int *argc);
uint32_t darwin_pdata_dirty(struct proc *p, uint32_t set, uint32_t clear);
int	darwin_pdata_pcontrol(struct proc *p, int set, int value);
void	darwin_pdata_container(struct proc *p, int set, char *path,
	    size_t size);
bool	darwin_pdata_sandboxed(struct proc *p, int set);
bool	darwin_pdata_vault(struct proc *p, int set, uint64_t *devp,
	    uint64_t *inop);
void	darwin_pdata_responsible(struct proc *p, int set, pid_t *pidp,
	    uint64_t *uidp);
struct darwin_csblob;
void	darwin_pdata_set_cs(struct proc *p, uint32_t flags,
	    struct darwin_csblob *cs, uint64_t textoff);
uint32_t darwin_pdata_cs(struct proc *p, struct darwin_csblob **csp,
	    uint64_t *textoff);
void	darwin_pdata_csflags(struct proc *p, uint32_t clear, uint32_t set,
	    uint32_t *oldp);
int	darwin_pdata_csflags_valid(struct proc *p, uint32_t set);
void	darwin_pdata_set_apple(struct proc *p, bool apple);
void	darwin_pdata_set_uuid(struct proc *p, const uint8_t uuid[16]);
void	darwin_pdata_set_dyld_info(struct proc *p, uint64_t addr,
	    uint64_t size);
void	darwin_pdata_uuid(struct proc *p, uint8_t uuid[16]);
void	darwin_pdata_set_arm64e(struct proc *p, bool arm64e);
bool	darwin_pdata_arm64e(struct proc *p);
bool	darwin_proc_apple(struct proc *p);
/*
 * iopolicysys's policies (darwin_proc.c), kept here: one slot per xnu
 * IOPOL_TYPE_* (0-14) and one for the disk policy's DARWIN_BG scope.
 */
#define	D_IOPOL_NSLOT		16
#define	D_IOPOL_SLOT_BG		15
int	darwin_pdata_iopol(struct proc *p, lwpid_t tid, int slot, int set);

/*
 * memorystatus (darwin_memstat.c): what xnu keeps of a process's jetsam
 * state, in its darwin_pdata (darwin_pthread.c).
 */
struct darwin_memstat {
	int32_t		priority;	/* effective, JETSAM_PRIORITY_* */
	int32_t		requested;	/* as set without an assertion */
	int32_t		assertion;	/* as set with one */
	int32_t		limit_active;	/* MB; <= 0: none */
	int32_t		limit_inactive;
	uint32_t	state;		/* xnu's P_MEMSTAT_* kept here */
	uint32_t	relaunch;	/* P_MEMSTAT_RELAUNCH_* */
	uint64_t	user_data;
};
typedef int darwin_memstat_fn(struct darwin_memstat *ms, uint32_t dirty,
    void *arg);
int	darwin_pdata_memstat(struct proc *p, darwin_memstat_fn *fn, void *arg);
void	darwin_memstat_default(struct proc *p, struct darwin_memstat *ms);
void	darwin_memstat_spawn(struct thread *td, uint16_t jetsam_flags,
	    int32_t priority, int32_t limit_active, int32_t limit_inactive);
int	darwin_memorystatus_control(struct thread *, void *);

/* darwin_apple.c: the Apple root, and its launchd as process 1 */
bool	darwin_apple_root_is(struct thread *td);
int	darwin_apple_exec(struct image_params *imgp, bool apple);
void	darwin_apple_exit(struct proc *p);
void	darwin_apple_exec_env(struct image_params *imgp);
void	darwin_apple_exec_vars(struct image_params *imgp);
pid_t	darwin_apple_pid(struct proc *p);
pid_t	darwin_apple_pid_in(struct thread *td, pid_t pid);
int	darwin_proc_rlimit_control(struct thread *, void *);
int	darwin_iopolicysys(struct thread *, void *);	/* darwin_proc.c */
int	darwin_identitysvc(struct thread *, void *);	/* darwin_proc.c */
int	darwin_persona(struct thread *, void *);	/* darwin_proc.c */
void	darwin_identitysvc_init(void);
void	darwin_identitysvc_fini(void);
int	darwin_getpid(struct thread *, void *);
int	darwin_getppid(struct thread *, void *);
int	darwin_kill(struct thread *, void *);

/* darwin_shared_region.c: the dyld shared cache, shared */
struct darwin_sr;
struct vm_map;
void	darwin_sr_hold(struct darwin_sr *sr);
void	darwin_sr_rele(struct darwin_sr *sr);
void	darwin_sr_exec(struct thread *td, struct proc *p, struct vm_map *map);
void	darwin_sr_setregs(struct thread *td);
u_long	darwin_sr_idle_look(int looks);
struct vnode;
bool	darwin_sr_has_root(struct vnode *root);
void	darwin_sr_fini(void);
/* darwin_idle.c: macOS's unused memory */
struct vm_page;
bool	darwin_idle_free(struct vm_page *m);
void	darwin_idle_start(void);
void	darwin_idle_fini(void);
int	darwin_shared_region_check_np(struct thread *, void *);
int	darwin_shared_region_map_and_slide_2_np(struct thread *, void *);
/* darwin_pthread.c: a process's shared region */
void	darwin_pdata_set_sr(struct proc *p, struct darwin_sr *sr, bool mapped);
void	darwin_pdata_set_sr_mapped(struct proc *p);
struct darwin_sr *darwin_pdata_sr(struct proc *p, bool *mapped);

/* darwin_coalition.c: coalitions */
struct darwin_coal;
struct darwin_coal_spawn {		/* held until the child joins */
	struct darwin_coal *c[2];	/* by COALITION_TYPE_ */
};
void	darwin_coalition_init(void);
void	darwin_coalition_fini(void);
int	darwin_coal_spawn_get(struct thread *td, uint64_t uaddr, uint64_t size,
	    struct darwin_coal_spawn *cs);
void	darwin_coal_spawn_adopt(struct proc *p2, struct darwin_coal_spawn *cs);
void	darwin_coal_spawn_release(struct darwin_coal_spawn *cs);
void	darwin_coal_ids(struct proc *p, uint64_t ids[2]);
int	darwin_coalition(struct thread *, void *);
int	darwin_coalition_info(struct thread *, void *);
int	darwin_coalition_ledger(struct thread *, void *);
/* mach_host_priv.c (mach.ko): tell cred's host a coalition terminated */
void	mach_coalition_notify(struct ucred *cred, uint64_t id, uint32_t flags);

/* darwin_cs.c: code signatures and csops */
struct ucred;
struct vnode;
int	darwin_cs_load(struct vnode *vp, struct ucred *cred, uint64_t off,
	    uint32_t size, struct darwin_csblob **csp);
uint32_t darwin_cs_flags(const struct darwin_csblob *cs);
#define	D_CS_APPLE_STRLEN	64	/* "executable_boothash=" + 40 + NUL */
bool	darwin_cs_apple_strings(const struct darwin_csblob *cs, char *cdhash,
	    char *boothash);
bool	darwin_cs_platform(struct proc *p);
bool	darwin_cs_entitled(struct proc *p, const char *key);
struct statfs;
void	darwin_vol_uuid(const struct statfs *sf, uint8_t u[16]);
uint32_t darwin_cs_exec_flags(uint32_t oldflags,
	    const struct darwin_csblob *cs, bool apple);
void	darwin_cs_hold(struct darwin_csblob *cs);
void	darwin_cs_rele(struct darwin_csblob *cs);
/* darwin_procinfo.c: proc_info beyond the caller's own path and regions */
int	darwin_procinfo(struct thread *, void *);
int	darwin_bsdthread_register(struct thread *, void *);
int	darwin_bsdthread_ctl(struct thread *, void *);
int	darwin_sigaction(struct thread *, void *);
int	darwin_semwait_signal(struct thread *, void *);

bool	darwin_sig_tramp(struct proc *p, uint64_t *trampp, uint64_t *tokenp);
int	darwin_bsdthread_create(struct thread *, void *);
int	darwin_bsdthread_terminate(struct thread *, void *);
int	darwin_pthread_kill(struct thread *, void *);
int	darwin_disable_threadsignal(struct thread *, void *);
void	darwin_cancel_init(void);
bool	darwin_thread_canceled(struct thread *td);
void	*darwin_proc_get_pthhash(struct proc *p);
bool	darwin_proc_set_pthhash(struct proc *p, void *h);

bool	darwin_wq_params(struct proc *p, uint64_t *wqthreadp, int *pthsizep,
	    uint32_t *tsd_offsetp);
void	*darwin_proc_get_wq(struct proc *p);
bool	darwin_proc_first_nosys(struct proc *p, u_int code);
bool	darwin_proc_set_wq(struct proc *p, void *wq);

/* darwin_kevent.c */
struct darwin_kevent_qos {		/* xnu bsd/sys/event.h kevent_qos_s */
	uint64_t	ident;
	int16_t		filter;
	uint16_t	flags;
	int32_t		qos;
	uint64_t	udata;
	uint32_t	fflags;
	uint32_t	xflags;
	int64_t		data;
	uint64_t	ext[4];
};
struct file;
int	darwin_kqueue(struct thread *, void *);
int	darwin_kevent(struct thread *, void *);
int	darwin_kevent64(struct thread *, void *);
int	darwin_kevent_qos(struct thread *, void *);
int	darwin_kevent_file(struct thread *td, struct file *fp,
	    const struct darwin_kevent_qos *changes, int nchanges,
	    uint64_t events, int nevents, u_int flags, int *copied);
uint64_t darwin_mach_time_now(void);		/* darwin_psynch_glue.c */
int	darwin_thread_switch(struct thread *, void *);	/* darwin_pthread.c */
int	darwin_swtch_pri(struct thread *, void *);	/* darwin_pthread.c */

/* darwin_workq.c */
void	darwin_workq_init(void);
u_int	darwin_workq_max_threads(bool constrained);
void	darwin_workq_free(void *wq);
void	darwin_workq_thread_exit(struct thread *td);
int	darwin_workq_allow_kill(struct thread *td, int enable);
bool	darwin_workq_kill_denied(struct proc *p, lwpid_t tid);
int	darwin_workq_open(struct thread *, void *);
int	darwin_workq_kernreturn(struct thread *, void *);

/* darwin_kqwl.c */
extern bool darwin_kqwl_ready;	/* kevent workqueue and workloops work */
void	darwin_kqwl_init(void);
/* darwin_iokit.c: this Mac's I/O Registry, in mach.ko's IOKit */
void	darwin_iokit_init(void);
void	darwin_iokit_fini(void);
int	darwin_iokit_trap(struct thread *td, void *argp);	/* trap 100 */
struct iokit_object;
void	darwin_hid_init(struct iokit_object *res);
void	darwin_hid_fini(void);
/* darwin_hidevent.c: the pointer and keyboard (IOHIDEventService) */
void	darwin_hidevent_init(struct iokit_object *res);
void	darwin_hidevent_fini(void);
void	darwin_hidevent_pointer(int32_t x, int32_t y, uint32_t buttons);
void	darwin_hidevent_scroll(int32_t dx, int32_t dy);
void	darwin_hidevent_key(uint32_t page, uint32_t usage, bool down);
/* An IOSharedDataQueue's memory: header, entries' header (darwin_iokit.c) */
#define	DARWIN_DQ_HEADER	12	/* queue size, head, tail */
#define	DARWIN_DQ_ENTRY_HEADER	4	/* the entry's size */
int	darwin_dataqueue_enqueue(char *kva, size_t size, const void *data,
	    uint32_t len, bool *wakep);
void	darwin_timesync_init(struct iokit_object *res);
/* darwin_bluetooth.c: IOBluetoothHCIController (bluetoothd's HID shim) */
void	darwin_bluetooth_init(struct iokit_object *res);
void	darwin_bluetooth_fini(void);
/* darwin_bootpolicy.c: BootPolicy (libbootpolicy -> apple_sep's pnon) */
void	darwin_bootpolicy_init(struct iokit_object *res);
struct linker_file;
void	*darwin_sep_lookup(const char *name, struct linker_file **lfp);
void	darwin_sep_release(struct linker_file *lf);
/* darwin_keystore.c: AppleKeyStore (libaks -> apple_sep's sks) */
void	darwin_keystore_init(struct iokit_object *res);
/* darwin_credman.c: AppleCredentialManager (LocalAuthentication's ACMLib) */
#define	DARWIN_ACM_ID_LEN	16	/* a context's external form */
#define	DARWIN_ACM_PASSWORD_MAX	128
void	darwin_credman_init(struct iokit_object *res);
bool	darwin_credman_password(const uint8_t *id, uint8_t *pw, size_t *lenp);
void	darwin_credman_verified(const uint8_t *id);
/* darwin_diskimage.c: AppleDiskImagesController (DiskImages2's driver) */
void	darwin_diskimage_init(struct iokit_object *res);
void	darwin_diskimage_fini(void);
bool	darwin_is_diskimage_fd(struct thread *td, int fd);
/* darwin_lifs.c: lifs.kext's service (FSKit's kernel half), calls logged */
void	darwin_lifs_init(struct iokit_object *res);
/* darwin_smc.c: AppleSMC with no keys (libSMC's key lists end) */
void	darwin_smc_init(struct iokit_object *res);
/* darwin_pvvideo.c: VideoToolbox's paravirtual decoder, /dev/darwin_pvvideo */
void	darwin_pvvideo_init(struct iokit_object *res);
void	darwin_pvvideo_fini(void);
/* darwin_fairplay.c: FairPlayIOKit for adid, /dev/darwin_fairplay */
void	darwin_fairplay_init(struct iokit_object *res);
void	darwin_fairplay_fini(void);
/* darwin_watchdog.c: IOWatchdog, never armed (watchdogd checks in) */
void	darwin_watchdog_init(struct iokit_object *res);
/* darwin_adt.c: /chosen and /defaults from this boot's ADT (libimage4) */
void	darwin_adt_init(struct iokit_object *pe);
bool	darwin_platform_uuid(uint8_t uuid[16]);
/* darwin_apfs.c: apfs.kext's registry objects for a container (no FS) */
bool	darwin_apfs_is_container(const uint8_t *b);
struct iokit_object *darwin_apfs_container(void *disk,
	    struct iokit_object *media, const uint8_t *nxsb, uint64_t size,
	    u_int unit);
/* darwin_diskimage.c: more nodes for a disk's blocks (disk as above) */
int	darwin_diskimage_alias(void *disk, const char *name, u_int unit);
bool	darwin_diskimage_node(const char *name, uint64_t *sizep);
/* darwin_mount.c: mount, unmount (a volume of those disks, as a tmpfs) */
int	darwin_mount(struct thread *, void *);
int	darwin_unmount(struct thread *, void *);
struct statfs;
bool	darwin_mount_is_disk(const struct statfs *sf);
void	darwin_apfs_fini(void);
void	darwin_apfs_init(struct iokit_object *res);
struct statfs;
const char *darwin_apfs_sys_device(struct thread *td, const struct statfs *sf);
bool	darwin_apfs_sys_uuid(struct thread *td, const struct statfs *sf,
	    uint8_t u[16]);
const char *darwin_apfs_boot_uuid(void);
const char *darwin_apfs_sys_name(struct thread *td, const struct statfs *sf);
bool	darwin_apfs_sys_volume(const char *dev);
void	darwin_pvgpu_init(struct iokit_object *pe);
void	darwin_pvgpu_fini(void);
void	darwin_iosurface_init(struct iokit_object *res);
/*
 * A set of call numbers already logged (selectors, traps), so each is
 * logged once: darwin_first_seen(set, n) is true the first time.  Numbers
 * past the set are logged at most once a second (darwin_iokit.c).
 */
#define	DARWIN_SEEN_MAX		512
typedef uint64_t darwin_seen_t[DARWIN_SEEN_MAX / 64];
bool	darwin_first_seen(darwin_seen_t seen, u_int n);
/* darwin_iokit.c's stub user client; one per service, static */
struct darwin_iokit_stub {
	const char	*cls;		/* its IOUserClientClass */
	darwin_seen_t	types;		/* connect types logged */
	darwin_seen_t	seen;		/* selectors logged */
};
void	darwin_iokit_stub_userclient(struct iokit_object *e,
	    struct darwin_iokit_stub *stub);
struct iokit_call;
int	darwin_iokit_stub_method(struct darwin_iokit_stub *stub,
	    uint32_t type, struct iokit_call *c);
void	darwin_iokit_log_call(const char *who, darwin_seen_t seen,
	    const struct iokit_call *c);
/* darwin_iosurface.c: IOSurfaceRoot; surfaces darwin.ko itself owns */
struct darwin_surface;
void	darwin_iosurface_fini(void);
struct darwin_surface *darwin_iosurface_create_kernel(uint32_t width,
	    uint32_t height, uint32_t bpe, uint32_t format);
void	darwin_iosurface_release(struct darwin_surface *s);
uint32_t darwin_iosurface_port(struct darwin_surface *s);
/*
 * darwin_iosevent.c: IOSurfaceSharedEvent, through the IOSurfaceRoot
 * connection: its state per connection, its methods (36, 38-41) and traps
 * (6, 7); each returns an IOReturn, or -1 when the selector isn't its.
 */
struct darwin_iosev_conn;
struct vmspace;
struct darwin_iosev_conn *darwin_iosev_conn_new(struct vmspace *vm);
void	darwin_iosev_conn_close(struct darwin_iosev_conn *ec);
int	darwin_iosev_method(struct darwin_iosev_conn *ec,
	    struct iokit_call *c);
int	darwin_iosev_trap(struct darwin_iosev_conn *ec, uint32_t index,
	    const uint64_t *args);
void	darwin_iosev_fini(void);
/* for the GPU's command buffers (darwin_pvgpu.c) */
struct iosev;
struct iosev *darwin_iosev_hold(uint32_t name);
void	darwin_iosev_drop(struct iosev *ev);
void	darwin_iosev_gpu_signal(struct iosev *ev, uint64_t v);
uint64_t darwin_iosev_value(struct iosev *ev);
struct vm_object;
/* darwin_pvgpu.c: memory the host's GPU can use in place (16K blocks) */
#define	DARWIN_GPU_PAGE		(16 * 1024)
int	darwin_gpu_pages(struct vm_object *obj, vm_size_t size);
void	darwin_pvgpu_cpu_access(void);
/* shape: width, height, bytes per row, format, offset (of the plane) */
bool	darwin_iosurface_object(uint32_t id, uint32_t plane,
	    struct vm_object **objp, vm_size_t *sizep, uint64_t shape[5]);
bool	darwin_iosurface_describe(struct vm_object *obj, char *buf,
	    size_t len);
/* darwin_necp.c: NECP clients, from FreeBSD's routing table */
void	darwin_necp_init(void);
void	darwin_necp_fini(void);
int	darwin_necp_open(struct thread *, void *);
int	darwin_necp_client_action(struct thread *, void *);
int	darwin_necp_match_policy(struct thread *, void *);
uint32_t darwin_if_functional_type(bool loopback);
/* darwin_kctl.c: kernel control sockets; ENOIOCTL for any other socket */
int	darwin_kctl_socket(struct thread *td);
int	darwin_kctl_ioctl(struct thread *td, int fd, u_long com, void *uaddr);
int	darwin_kctl_connect(struct thread *td, int fd, const void *uaddr,
	    size_t len);
int	darwin_kctl_send(struct thread *td, int fd, const void *ubuf,
	    size_t len, bool addressed);
/* darwin_ifioctl.c: a network interface's type, link and quality */
int	darwin_if_ioctl(struct thread *td, int fd, u_long com, void *uaddr);
struct socket;
struct sockaddr;
int	darwin_necp_sock_register(struct thread *, struct socket *,
	    const uint8_t id[16]);
void	darwin_necp_sock_assign(struct thread *, struct socket *,
	    const struct sockaddr *);
int	darwin_kqwl_fini(void);
int	darwin_kqwl_workq_fp(struct thread *td, struct file **fpp);
int	darwin_kevent_id(struct thread *, void *);
int	darwin_kqueue_workloop_ctl(struct thread *, void *);

/* darwin_psynch_glue.c, darwin_psynch.c */
void	darwin_psynch_init(void);
void	darwin_psynch_fini(void);
void	darwin_psynch_thread_exit(struct thread *td);
void	darwin_psynch_proc_exit(struct proc *p);
void	_pth_proc_hashdelete(struct proc *p);
int	darwin_psynch_mutexwait(struct thread *, void *);
int	darwin_psynch_mutexdrop(struct thread *, void *);
int	darwin_psynch_cvbroad(struct thread *, void *);
int	darwin_psynch_cvsignal(struct thread *, void *);
int	darwin_psynch_cvwait(struct thread *, void *);
int	darwin_psynch_cvclrprepost(struct thread *, void *);
int	darwin_psynch_rw_rdlock(struct thread *, void *);
int	darwin_psynch_rw_longrdlock(struct thread *, void *);
int	darwin_psynch_rw_wrlock(struct thread *, void *);
int	darwin_psynch_rw_yieldwrlock(struct thread *, void *);
int	darwin_psynch_rw_unlock(struct thread *, void *);
int	darwin_psynch_rw_unlock2(struct thread *, void *);
int	darwin_psynch_rw_nothing(struct thread *, void *);
bool	darwin_syscall_canceled(struct thread *td, u_int code);
int	darwin_settid(struct thread *, void *);
void	darwin_settid_enter(struct thread *td);
void	darwin_settid_leave(struct thread *td);
int	darwin_pthread_markcancel(struct thread *, void *);
int	darwin_pthread_canceled(struct thread *, void *);

/* darwin_signal.c */
struct ksiginfo;
struct __sigset;
void	darwin_sendsig(void (*catcher)(int), struct ksiginfo *ksi,
	    struct __sigset *mask);
int	darwin_sigreturn(struct thread *, void *);
int	darwin_trapsignal(struct thread *td, struct ksiginfo *ksi);
void	darwin_trap_log(struct thread *td, int sig, uint64_t addr);
/* mach_exception.c (mach.ko) */
int	mach_exception_triage(int exception, int64_t code, int64_t subcode);

/* darwin_ulock.c */
void	darwin_ulock_init(void);
void	darwin_ulock_fini(void);
int	darwin_ulock_wait(struct thread *, void *);
int	darwin_ulock_wait2(struct thread *, void *);
int	darwin_ulock_wake(struct thread *, void *);

/*
 * From mach.ko (compat/mach/mach_semaphore.c, mach_darwin.c), which
 * darwin.ko depends on; darwin.ko includes no Mach headers, so a port
 * name is spelled out here (sys/mach/port.h). The flags must match
 * mach_semaphore.c's SEMA_WAIT_*.
 */
typedef uint32_t mach_port_name_t;
#define	MACH_PORT_NAME_NULL	0
#define	DARWIN_SEMA_WAIT_SIGNAL	0x1
#define	DARWIN_SEMA_WAIT_TIMED	0x2
int	semaphore_wait_names(uint32_t wait_name, uint32_t signal_name,
	    int flags, unsigned int sec, int nsec);
int	semaphore_signal_internal_trap(mach_port_name_t name);
int	mach_darwin_thread_port(struct thread *td, mach_port_name_t *namep);
int	mach_darwin_port_to_thread(mach_port_name_t name, pid_t *pidp,
	    lwpid_t *tidp);
int	mach_darwin_port_deallocate(mach_port_name_t name);
/*
 * mach_dobj.c: ports for darwin.ko's objects (IKOT_DARWIN_OBJECT); see
 * there.  Ports are void *.  no_senders gets only the port; the object
 * is found from it under darwin.ko's own lock.
 */
struct mach_dobj_ops {
	const char	*name;
	void		(*no_senders)(void *port);
};
void	*mach_dobj_port_alloc(void *obj, const struct mach_dobj_ops *ops);
mach_port_name_t mach_dobj_copyout_send(void *port);
void	*mach_dobj_lookup(mach_port_name_t name,
	    const struct mach_dobj_ops *ops, void **portp);
u_int	mach_dobj_senders(void *port);
void	mach_dobj_port_destroy(void *port);
void	mach_dobj_drain(void);
/* mach_fileport.c: fileports (darwin_file.c's syscalls 430, 431) */
int	mach_fileport_makeport(struct thread *td, int fd,
	    mach_port_name_t *namep);
int	mach_fileport_makefd(struct thread *td, mach_port_name_t name,
	    int *fdp);
/* mach_thread_act.c: thread_info's dispatch queue address (darwin_pthread.c) */
extern uint64_t	(*mach_thread_dispatch_qaddr_hook)(struct proc *p,
		    uint64_t thread_handle);
/* proc_info.c: the pid in audit tokens (darwin_apple.c) */
extern pid_t	(*mach_darwin_pid_hook)(struct proc *p);
/* proc_info.c: whether p runs in the Apple root, for task_server.c */
extern bool	(*mach_darwin_apple_hook)(struct proc *p);
/* kern/task.c: task_info(TASK_DYLD_INFO) (darwin_pthread.c) */
extern void	(*mach_dyld_info_hook)(struct proc *p, uint64_t *addr,
		    uint64_t *size);
int	sys_semaphore_signal_trap(struct thread *, void *);
int	sys_semaphore_signal_all_trap(struct thread *, void *);
int	sys_semaphore_signal_thread_trap(struct thread *, void *);
int	sys_semaphore_wait_trap(struct thread *, void *);
int	sys_semaphore_wait_signal_trap(struct thread *, void *);
int	sys_semaphore_timedwait_trap(struct thread *, void *);
int	sys_semaphore_timedwait_signal_trap(struct thread *, void *);

/* darwin_proc.c */
const char *darwin_path_view(const char *path);
int	darwin_sigprocmask(struct thread *, void *);
int	darwin_abort_with_payload(struct thread *, void *);
int	darwin_terminate_with_payload(struct thread *, void *);
int	darwin_proc_info(struct thread *, void *);
int	darwin_proc_info_extended_id(struct thread *, void *);
int	darwin_fork(struct thread *, void *);
int	darwin_vfork(struct thread *, void *);
int	darwin_wait4(struct thread *, void *);
int	darwin_getrusage(struct thread *, void *);
int	darwin_sigpending(struct thread *, void *);
int	darwin_sigsuspend(struct thread *, void *);
int	darwin_setitimer(struct thread *, void *);
int	darwin_getitimer(struct thread *, void *);
int	darwin_reboot(struct thread *, void *);
int	darwin_system_override(struct thread *, void *);
int	darwin_ptrace(struct thread *, void *);
int	darwin_waitid(struct thread *, void *);
/* darwin_spawn.c */
int	darwin_posix_spawn(struct thread *, void *);
/* darwin_file.c: an open with Darwin's flags (O_SYMLINK as xnu's) */
int	darwin_kern_openat(struct thread *td, int fd, const char *path,
	    enum uio_seg seg, int dflags, int mode);
/* mach_traps.c (mach.ko): posix_spawn port actions, applied to p's task */
int	mach_spawn_port_actions(struct proc *p, const void *acts, int count,
	    int proctype);
/* mach_traps.c (mach.ko): target names the caller's own task */
int	mach_darwin_task_is_self(mach_port_name_t target);
/* proc_info.c (mach.ko): xnu's p_uniqueid and p_idversion */
uint64_t mach_proc_uniqueid(struct proc *p);
int32_t	mach_proc_idversion(struct proc *p);
/* mach_voucher.c (mach.ko): the voucher traps */
int	mach_darwin_host_create_mach_voucher(struct thread *, void *);
int	mach_darwin_voucher_extract_attr_recipe(struct thread *, void *);
/* mach_task_ident.c (mach.ko): pid_for_task */
int	mach_darwin_pid_for_task(struct thread *, void *);
/* mach_syscall_wire.c (mach.ko): mach_msg_overwrite_trap */
int	mach_darwin_msg_overwrite(struct thread *, void *);
/* mach_traps.c (mach.ko): thread_get_special_reply_port */
mach_port_name_t	mach_darwin_special_reply_port(void);
/* mach_audit.c (mach.ko): audit sessions, as xnu */
int	mach_darwin_auditon(struct thread *, void *);
int	mach_darwin_getauid(struct thread *, void *);
int	mach_darwin_setauid(struct thread *, void *);
int	mach_darwin_getaudit_addr(struct thread *, void *);
int	mach_darwin_setaudit_addr(struct thread *, void *);
int	mach_darwin_audit_session_self(struct thread *, void *);
int	mach_darwin_audit_session_join(struct thread *, void *);
int	mach_darwin_audit_session_port(struct thread *, void *);
/* mach_work_interval.c: work_interval_ctl (499) */
int	mach_darwin_work_interval_ctl(struct thread *, void *);
int	mach_audit_session_join_login(struct proc *);
/* ipc_pset.c (mach.ko): kevent_qos's data_out buffer for EVFILT_MACHPORT */
int	mach_kevent_data_begin(uint64_t out, uint64_t size);
uint64_t	mach_kevent_data_end(void);
/* darwin_sysctl.c */
int	darwin_sysctl(struct thread *, void *);
int	darwin_sysctlbyname(struct thread *, void *);
int	darwin_mach_vm_allocate(struct thread *, void *);
int	darwin_mach_vm_deallocate(struct thread *, void *);
int	darwin_mach_vm_map(struct thread *, void *);
int	darwin_mach_vm_protect(struct thread *, void *);
int	darwin_mach_vm_purgable_control(struct thread *, void *);

int	darwin_commpage_init(void);
void	darwin_commpage_fini(void);
int	darwin_commpage_map(struct vm_map *map);

/*
 * What Darwin processes do that darwin.ko doesn't (calls not implemented,
 * options not translated, methods stubbed) goes to the system log only:
 * kern.info, which syslogd writes to /var/log/messages and not the console
 * (syslog.conf's console line takes kern.warning and up).  The Apple jail
 * runs ~100 processes and logged hundreds of lines a second; on the console
 * that scrolled the TTY past use, so a crashed compositor could not be
 * restarted from it.  The module's own load and unload messages, and real
 * trouble, stay printf.  (Until syslogd opens /dev/klog at boot, log() goes
 * to the console too.)
 */
#define	darwin_log(...)		log(LOG_INFO, __VA_ARGS__)

#define	DARWIN_DPRINTF(...) do {					\
	if (darwin_debug)						\
		darwin_log("darwin: " __VA_ARGS__);			\
} while (0)

#endif /* !_COMPAT_DARWIN_DARWIN_H_ */
