/*
 * proc_info (xnu syscall 336) beyond the caller's own path and regions
 * (those stay in darwin_proc.c), as xnu-7195's bsd/kern/proc_info.c:
 *
 *   LISTPIDS     all, by process group, tty, uid, ruid or parent; zombies too
 *   PIDINFO      PROC_PIDTBSDINFO, PROC_PIDTASKINFO, PROC_PIDPATHINFO,
 *                PROC_PIDT_SHORTBSDINFO,
 *                PROC_PIDUNIQIDENTIFIERINFO, PROC_PIDT_BSDINFOWITHUNIQID,
 *                PROC_PIDCOALITIONINFO, PROC_PIDEXITREASONBASICINFO, for
 *                any process (xnu's same-user rule; root sees all)
 *   SETCONTROL   the caller's process control value and thread name
 *   TERMINATE    SIGTERM, as xnu without memorystatus
 *   DIRTYCONTROL memorystatus dirty tracking: the state is kept and reported
 *                (there is no jetsam or idle exit acting on it)
 *   PIDRUSAGE    proc_pid_rusage(): rusage_info v0 to v6, live or zombie
 *   SET_DYLD_IMAGES  (newer xnu) the caller's dyld_all_image_infos, which
 *                task_info(TASK_DYLD_INFO) reports from then on
 *
 * SET_DYLD_IMAGES: the dyld the kernel loads switches to the copy in the
 * shared cache and unmaps itself, all but its __DATA_DIRTY (the
 * __all_image_info the kernel was given at exec); the cache's dyld then
 * names its own here.  Without it, TASK_DYLD_INFO kept the old one, whose
 * image list and compact info point into the unmapped __TPRO_CONST
 * allocator: PerfPowerServices died (SIGBUS) reading itself through
 * dyld_process_create_for_task.
 *
 * launchd needs these to know a process it did not start (its "anonymous
 * jobs") and to list, track and stop its jobs.
 *
 * My choices where FreeBSD has no counterpart: p_stat is SIDL, SZOMB, SSTOP
 * or else SRUN (what xnu's p_stat holds for a live process); the unique id
 * is the start time in microseconds since boot times 100000 plus the pid
 * (stable for a process, different for a reused pid), p_idversion its low
 * 32 bits, never 0 (mach.ko's mach_proc_uniqueid/idversion, which audit
 * tokens carry too); p_uuid is the executable's LC_UUID, kept from exec
 * (logd harvests its format strings by it); e_tdev is FreeBSD's
 * tty dev_t, NODEV without a tty; pbi_name is p_comm; pbi_pjobc is 0.
 * No exit reasons are kept (xnu's os_reason), so PROC_PIDEXITREASONBASICINFO
 * answers ENOENT, as xnu does for a process that exited without one.
 * rusage_info: times in mach_absolute_time units (CNTVCT_EL0), a zombie's
 * including its reaped children's (FreeBSD folds them in at exit), its
 * exit time the time of the call; the resident size and phys footprint are
 * the resident pages, the lifetime maximum ru_maxrss; the energy, QoS,
 * wakeup and disk counters stay 0.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/filedesc.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/mutex.h>
#include <sys/priv.h>
#include <sys/proc.h>
#include <sys/resourcevar.h>
#include <sys/signalvar.h>
#include <sys/sx.h>
#include <sys/syscallsubr.h>
#include <sys/sysent.h>
#include <sys/time.h>
#include <sys/tty.h>
#include <sys/ucred.h>
#include <sys/vnode.h>
#include <sys/wait.h>

#include <vm/vm.h>
#include <vm/pmap.h>
#include <vm/vm_map.h>
#include <vm/vm_extern.h>

#include <machine/armreg.h>

#include <compat/darwin/darwin.h>

/* bsd/sys/proc_info.h */
#define	D_CALL_LISTPIDS		1
#define	D_CALL_PIDINFO		2
#define	D_CALL_SETCONTROL	5
#define	D_CALL_TERMINATE	7
#define	D_CALL_DIRTYCONTROL	8
#define	D_CALL_PIDRUSAGE	9
#define	D_CALL_SET_DYLD_IMAGES	15

#define	D_PROC_ALL_PIDS		1
#define	D_PROC_PGRP_ONLY	2
#define	D_PROC_TTY_ONLY		3
#define	D_PROC_UID_ONLY		4
#define	D_PROC_RUID_ONLY	5
#define	D_PROC_PPID_ONLY	6
#define	D_PROC_KDBG_ONLY	7

#define	D_PROC_PIDTBSDINFO		3
#define	D_PROC_PIDTASKINFO		4
#define	D_PROC_PIDPATHINFO		11
#define	D_PROC_PIDT_SHORTBSDINFO	13
#define	D_PROC_PIDUNIQIDENTIFIERINFO	17
#define	D_PROC_PIDT_BSDINFOWITHUNIQID	18
#define	D_PROC_PIDCOALITIONINFO		20
#define	D_PROC_PIDEXITREASONBASICINFO	25
#define	D_PROC_PIDPATHINFO_MAXSIZE	(4 * 1024)
#define	D_MAXPATHLEN			1024

#define	D_PROC_FLAG_SYSTEM	0x1
#define	D_PROC_FLAG_TRACED	0x2
#define	D_PROC_FLAG_INEXIT	0x4
#define	D_PROC_FLAG_PPWAIT	0x8
#define	D_PROC_FLAG_LP64	0x10
#define	D_PROC_FLAG_SLEADER	0x20
#define	D_PROC_FLAG_CTTY	0x40
#define	D_PROC_FLAG_CONTROLT	0x80
#define	D_PROC_FLAG_PC_SHIFT	9	/* PROC_FLAG_PC_THROTTLE 0x200 .. */
#define	D_PROC_FLAG_PSUGID	0x2000
#define	D_PROC_FLAG_EXEC	0x4000

/* bsd/sys/proc_internal.h p_stat */
#define	D_SIDL		1
#define	D_SRUN		2
#define	D_SSTOP		4
#define	D_SZOMB		5

/* SETCONTROL flavors and the pcontrol range (P_PCMAX) */
#define	D_PROC_SELFSET_PCONTROL		1
#define	D_PROC_SELFSET_THREADNAME	2
#define	D_PROC_SELFSET_VMRSRCOWNER	3
#define	D_PROC_SELFSET_DELAYIDLESLEEP	4
#define	D_P_PCMAX			3
#define	D_MAXTHREADNAMESIZE		64

/* DIRTYCONTROL: flavors, PROC_DIRTY_* in and out, xnu's P_DIRTY_* state */
#define	D_PROC_DIRTYCONTROL_TRACK	1
#define	D_PROC_DIRTYCONTROL_SET		2
#define	D_PROC_DIRTYCONTROL_GET		3
#define	D_PROC_DIRTYCONTROL_CLEAR	4
#define	D_PROC_DIRTY_TRACK		0x1
#define	D_PROC_DIRTY_ALLOW_IDLE_EXIT	0x2
#define	D_PROC_DIRTY_DEFER		0x4
#define	D_PROC_DIRTY_LAUNCH_IN_PROGRESS	0x8
#define	D_PROC_DIRTY_DEFER_ALWAYS	0x10
#define	D_PROC_DIRTY_TRACKED		0x1
#define	D_PROC_DIRTY_ALLOWS_IDLE_EXIT	0x2
#define	D_PROC_DIRTY_IS_DIRTY		0x4
#define	D_PROC_DIRTY_LAUNCH_IS_IN_PROGRESS 0x8
#define	D_P_DIRTY_TRACK			0x1
#define	D_P_DIRTY_ALLOW_IDLE_EXIT	0x2
#define	D_P_DIRTY_DEFER			0x4
#define	D_P_DIRTY			0x8
#define	D_P_DIRTY_SHUTDOWN		0x10
#define	D_P_DIRTY_LAUNCH_IN_PROGRESS	0x200
#define	D_P_DIRTY_DEFER_ALWAYS		0x400
#define	D_P_DIRTY_IS_DIRTY		(D_P_DIRTY | D_P_DIRTY_SHUTDOWN)

struct darwin_proc_bsdinfo {
	uint32_t	pbi_flags;
	uint32_t	pbi_status;
	uint32_t	pbi_xstatus;
	uint32_t	pbi_pid;
	uint32_t	pbi_ppid;
	uint32_t	pbi_uid;
	uint32_t	pbi_gid;
	uint32_t	pbi_ruid;
	uint32_t	pbi_rgid;
	uint32_t	pbi_svuid;
	uint32_t	pbi_svgid;
	uint32_t	rfu_1;
	char		pbi_comm[16];
	char		pbi_name[32];
	uint32_t	pbi_nfiles;
	uint32_t	pbi_pgid;
	uint32_t	pbi_pjobc;
	uint32_t	e_tdev;
	uint32_t	e_tpgid;
	int32_t		pbi_nice;
	uint64_t	pbi_start_tvsec;
	uint64_t	pbi_start_tvusec;
};
CTASSERT(sizeof(struct darwin_proc_bsdinfo) == 136);

#define	D_POLICY_TIMESHARE	1
#define	D_BASEPRI_DEFAULT	31

struct darwin_proc_taskinfo {
	uint64_t	pti_virtual_size;
	uint64_t	pti_resident_size;
	uint64_t	pti_total_user;
	uint64_t	pti_total_system;
	uint64_t	pti_threads_user;
	uint64_t	pti_threads_system;
	int32_t		pti_policy;
	int32_t		pti_faults;
	int32_t		pti_pageins;
	int32_t		pti_cow_faults;
	int32_t		pti_messages_sent;
	int32_t		pti_messages_received;
	int32_t		pti_syscalls_mach;
	int32_t		pti_syscalls_unix;
	int32_t		pti_csw;
	int32_t		pti_threadnum;
	int32_t		pti_numrunning;
	int32_t		pti_priority;
};
CTASSERT(sizeof(struct darwin_proc_taskinfo) == 96);

struct darwin_proc_bsdshortinfo {
	uint32_t	pbsi_pid;
	uint32_t	pbsi_ppid;
	uint32_t	pbsi_pgid;
	uint32_t	pbsi_status;
	char		pbsi_comm[16];
	uint32_t	pbsi_flags;
	uint32_t	pbsi_uid;
	uint32_t	pbsi_gid;
	uint32_t	pbsi_ruid;
	uint32_t	pbsi_rgid;
	uint32_t	pbsi_svuid;
	uint32_t	pbsi_svgid;
	uint32_t	pbsi_rfu;
};
CTASSERT(sizeof(struct darwin_proc_bsdshortinfo) == 64);

struct darwin_proc_uniqidentifierinfo {
	uint8_t		p_uuid[16];
	uint64_t	p_uniqueid;
	uint64_t	p_puniqueid;
	int32_t		p_idversion;
	uint32_t	p_reserve2;
	uint64_t	p_reserve3;
	uint64_t	p_reserve4;
};
CTASSERT(sizeof(struct darwin_proc_uniqidentifierinfo) == 56);

struct darwin_proc_bsdinfowithuniqid {
	struct darwin_proc_bsdinfo		pbsd;
	struct darwin_proc_uniqidentifierinfo	p_uniqidentifier;
};

struct darwin_proc_pidcoalitioninfo {
	uint64_t	coalition_id[2];	/* by COALITION_TYPE_ */
	uint64_t	reserved1;
	uint64_t	reserved2;
	uint64_t	reserved3;
};
CTASSERT(sizeof(struct darwin_proc_pidcoalitioninfo) == 40);

struct darwin_proc_exitreasonbasicinfo {
	uint32_t	beri_namespace;
	uint64_t	beri_code;
	uint64_t	beri_flags;
	uint32_t	beri_reason_buf_size;
} __packed;
CTASSERT(sizeof(struct darwin_proc_exitreasonbasicinfo) == 24);

/* bsd/sys/resource.h rusage_info_v6; each older version is a prefix */
struct darwin_rusage_info {
	uint8_t		ri_uuid[16];
	uint64_t	ri_user_time;
	uint64_t	ri_system_time;
	uint64_t	ri_pkg_idle_wkups;
	uint64_t	ri_interrupt_wkups;
	uint64_t	ri_pageins;
	uint64_t	ri_wired_size;
	uint64_t	ri_resident_size;
	uint64_t	ri_phys_footprint;
	uint64_t	ri_proc_start_abstime;
	uint64_t	ri_proc_exit_abstime;		/* v0 ends */
	uint64_t	ri_child_user_time;
	uint64_t	ri_child_system_time;
	uint64_t	ri_child_pkg_idle_wkups;
	uint64_t	ri_child_interrupt_wkups;
	uint64_t	ri_child_pageins;
	uint64_t	ri_child_elapsed_abstime;	/* v1 ends */
	uint64_t	ri_diskio_bytesread;
	uint64_t	ri_diskio_byteswritten;		/* v2 ends */
	uint64_t	ri_cpu_time_qos[7];
	uint64_t	ri_billed_system_time;
	uint64_t	ri_serviced_system_time;	/* v3 ends */
	uint64_t	ri_logical_writes;
	uint64_t	ri_lifetime_max_phys_footprint;
	uint64_t	ri_instructions;
	uint64_t	ri_cycles;
	uint64_t	ri_billed_energy;
	uint64_t	ri_serviced_energy;
	uint64_t	ri_interval_max_phys_footprint;
	uint64_t	ri_runnable_time;		/* v4 ends */
	uint64_t	ri_flags;			/* v5 ends */
	uint64_t	ri_v6[11];
	uint64_t	ri_reserved[9];
};
CTASSERT(sizeof(struct darwin_rusage_info) == 464);

/* sizeof(struct rusage_info_vN), by flavor N */
static const uint32_t darwin_rusage_size[] = {
	96, 144, 160, 232, 296, 304, 464
};

/* Everything PIDINFO reports, gathered under the locks. */
struct darwin_pinfo {
	struct darwin_proc_bsdinfo		bsd;
	struct darwin_proc_uniqidentifierinfo	uniq;
};

/* mach.ko's, which audit tokens carry too (val[7]) */
static uint64_t
darwin_uniqueid(struct proc *p)
{

	return (mach_proc_uniqueid(p));
}

/* proctree_lock held shared, p locked */
static void
darwin_pinfo_fill(struct proc *p, struct darwin_pinfo *pi)
{
	struct darwin_proc_bsdinfo *b = &pi->bsd;
	struct ucred *cr = p->p_ucred;
	struct session *s;
	struct timeval bt, start;
	struct tty *tp;
	uint32_t flags = 0;

	memset(pi, 0, sizeof(*pi));
	/* as Darwin programs see them: the Apple root's launchd is 1 */
	b->pbi_pid = darwin_apple_pid(p);
	b->pbi_ppid = b->pbi_pid == 1 || p->p_pptr == NULL ? 0 :
	    darwin_apple_pid(p->p_pptr);
	if (p->p_state == PRS_NEW)
		b->pbi_status = D_SIDL;
	else if (p->p_state == PRS_ZOMBIE)
		b->pbi_status = D_SZOMB;
	else if (P_SHOULDSTOP(p))
		b->pbi_status = D_SSTOP;
	else
		b->pbi_status = D_SRUN;
	if (p->p_state == PRS_ZOMBIE)
		b->pbi_xstatus = KW_EXITCODE(p->p_xexit, p->p_xsig);
	strlcpy(b->pbi_comm, p->p_comm, sizeof(b->pbi_comm));
	strlcpy(b->pbi_name, p->p_comm, sizeof(b->pbi_name));

	if (p->p_flag & P_SYSTEM)
		flags |= D_PROC_FLAG_SYSTEM;
	if (p->p_flag & P_TRACED)
		flags |= D_PROC_FLAG_TRACED;
	if (p->p_flag & P_WEXIT)
		flags |= D_PROC_FLAG_INEXIT;
	if (p->p_flag & P_PPWAIT)
		flags |= D_PROC_FLAG_PPWAIT;
	if (SV_PROC_FLAG(p, SV_LP64))
		flags |= D_PROC_FLAG_LP64;
	if (p->p_flag & P_CONTROLT)
		flags |= D_PROC_FLAG_CONTROLT;
	if (p->p_flag & P_SUGID)
		flags |= D_PROC_FLAG_PSUGID;
	if (p->p_flag & P_EXEC)
		flags |= D_PROC_FLAG_EXEC;

	b->e_tdev = (uint32_t)-1;	/* xnu's NODEV */
	if (p->p_pgrp != NULL) {
		b->pbi_pgid = p->p_pgrp->pg_id;
		s = p->p_pgrp->pg_session;
		if (s != NULL) {
			if (s->s_leader == p)
				flags |= D_PROC_FLAG_SLEADER;
			tp = s->s_ttyp;
			if (tp != NULL) {
				flags |= D_PROC_FLAG_CTTY;
				b->e_tdev = (uint32_t)tty_udev(tp);
				if (tp->t_pgrp != NULL)
					b->e_tpgid = tp->t_pgrp->pg_id;
			}
		}
	}
	b->pbi_flags = flags;

	if (cr != NULL) {
		b->pbi_uid = cr->cr_uid;
		b->pbi_gid = cr->cr_gid;
		b->pbi_ruid = cr->cr_ruid;
		b->pbi_rgid = cr->cr_rgid;
		b->pbi_svuid = cr->cr_svuid;
		b->pbi_svgid = cr->cr_svgid;
	}
	if (p->p_fd != NULL)
		b->pbi_nfiles = p->p_fd->fd_nfiles;
	b->pbi_nice = p->p_nice;
	getboottime(&bt);
	start = p->p_stats->p_start;
	timevaladd(&start, &bt);
	b->pbi_start_tvsec = start.tv_sec;
	b->pbi_start_tvusec = start.tv_usec;

	pi->uniq.p_uniqueid = darwin_uniqueid(p);
	pi->uniq.p_puniqueid = darwin_uniqueid(p->p_pptr);
	pi->uniq.p_idversion = mach_proc_idversion(p);
}

/* xnu: another user's process only for root (PRIV_GLOBAL_PROC_INFO) */
static int
darwin_same_user(struct thread *td, struct proc *p)
{

	if (td->td_ucred->cr_uid == 0)
		return (0);
	return (td->td_ucred->cr_uid == p->p_ucred->cr_uid ? 0 : EPERM);
}

static uint64_t	darwin_tv_abs(const struct timeval *tv, uint64_t freq);

/*
 * PROC_PIDTASKINFO (xnu fill_taskprocinfo()): what sysmond, and with it
 * Activity Monitor, shows of each process.  Times are in
 * mach_absolute_time units.  Not counted here, so 0: the live threads' own
 * share of the times, copy-on-write faults and system calls.  The policy
 * is POLICY_TIMESHARE and the priority xnu's default, for every process.
 */
static int
darwin_pidtaskinfo(struct thread *td, int pid, void *ubuf, uint32_t bufsize)
{
	struct darwin_proc_taskinfo ti;
	struct rusage ru;
	struct thread *t;
	struct timeval ut, st;
	struct vmspace *vm;
	struct proc *p;
	int error;

	if (bufsize < sizeof(ti))
		return (ENOMEM);
	if ((p = pfind(pid)) == NULL)
		return (ESRCH);
	if ((error = darwin_same_user(td, p)) != 0) {
		PROC_UNLOCK(p);
		return (error);
	}
	/* an exiting process can't be held, and its memory is going */
	if ((p->p_flag & P_WEXIT) != 0) {
		PROC_UNLOCK(p);
		return (ESRCH);
	}
	memset(&ti, 0, sizeof(ti));
	PROC_STATLOCK(p);
	rufetch(p, &ru);
	calcru(p, &ut, &st);
	PROC_STATUNLOCK(p);
	FOREACH_THREAD_IN_PROC(p, t) {
		ti.pti_threadnum++;
		if (TD_IS_RUNNING(t) || TD_ON_RUNQ(t))
			ti.pti_numrunning++;
	}
	_PHOLD(p);
	PROC_UNLOCK(p);

	ti.pti_total_user = darwin_tv_abs(&ut, MACH_ABSTIME_HZ);
	ti.pti_total_system = darwin_tv_abs(&st, MACH_ABSTIME_HZ);
	ti.pti_policy = D_POLICY_TIMESHARE;
	ti.pti_priority = D_BASEPRI_DEFAULT;
	ti.pti_faults = (int32_t)(ru.ru_minflt + ru.ru_majflt);
	ti.pti_pageins = (int32_t)ru.ru_majflt;
	ti.pti_messages_sent = (int32_t)ru.ru_msgsnd;
	ti.pti_messages_received = (int32_t)ru.ru_msgrcv;
	ti.pti_csw = (int32_t)(ru.ru_nvcsw + ru.ru_nivcsw);
	if ((vm = vmspace_acquire_ref(p)) != NULL) {
		ti.pti_virtual_size = vm->vm_map.size;
		ti.pti_resident_size =
		    ptoa((uint64_t)vmspace_resident_count(vm));
		vmspace_free(vm);
	}
	PRELE(p);
	error = copyout(&ti, ubuf, sizeof(ti));
	if (error == 0)
		td->td_retval[0] = sizeof(ti);
	return (error);
}

static int
darwin_pidinfo(struct thread *td, int pid, int flavor, uint64_t arg,
    void *ubuf, uint32_t bufsize)
{
	struct darwin_pinfo pi;
	struct darwin_proc_bsdshortinfo sh;
	struct proc *p;
	struct vnode *vp = NULL;
	char *path, *freepath, *buf;
	uint32_t size, pcf = 0;
	int error, findzomb = 0, check_same = 1;

	switch (flavor) {
	case D_PROC_PIDTASKINFO:
		return (darwin_pidtaskinfo(td, pid, ubuf, bufsize));
	case D_PROC_PIDTBSDINFO:
		size = sizeof(struct darwin_proc_bsdinfo);
		break;
	case D_PROC_PIDPATHINFO:
		size = D_MAXPATHLEN;
		check_same = 0;
		break;
	case D_PROC_PIDT_SHORTBSDINFO:
		size = sizeof(struct darwin_proc_bsdshortinfo);
		check_same = 0;
		break;
	case D_PROC_PIDUNIQIDENTIFIERINFO:
		size = sizeof(struct darwin_proc_uniqidentifierinfo);
		check_same = 0;
		break;
	case D_PROC_PIDT_BSDINFOWITHUNIQID:
		size = sizeof(struct darwin_proc_bsdinfowithuniqid);
		break;
	case D_PROC_PIDCOALITIONINFO:
		size = sizeof(struct darwin_proc_pidcoalitioninfo);
		check_same = 0;
		break;
	case D_PROC_PIDEXITREASONBASICINFO:
		size = sizeof(struct darwin_proc_exitreasonbasicinfo);
		break;
	default:
		DARWIN_DPRINTF("pid %d: proc_info pid %d flavor %d not "
		    "supported\n", td->td_proc->p_pid, pid, flavor);
		return (ENOTSUP);
	}
	if (bufsize < size)
		return (ENOMEM);
	if (flavor == D_PROC_PIDPATHINFO && bufsize > D_PROC_PIDPATHINFO_MAXSIZE)
		return (EOVERFLOW);
	if ((flavor != D_PROC_PIDPATHINFO && arg != 0) ||
	    flavor == D_PROC_PIDEXITREASONBASICINFO)
		findzomb = 1;

	sx_slock(&proctree_lock);
	p = findzomb ? pfind_any(pid) : pfind(pid);
	if (p == NULL) {
		sx_sunlock(&proctree_lock);
		return (ESRCH);
	}
	if (check_same && (error = darwin_same_user(td, p)) != 0) {
		PROC_UNLOCK(p);
		sx_sunlock(&proctree_lock);
		return (error);
	}
	if (flavor == D_PROC_PIDEXITREASONBASICINFO) {
		/*
		 * xnu proc_pidexitreasoninfo(): only the parent, or the
		 * debugger waiting to be it; ENOENT without a reason, and
		 * none is kept here.
		 */
		error = p->p_pptr == td->td_proc ||
		    ((p->p_flag & P_TRACED) != 0 &&
		    p->p_oppid == td->td_proc->p_pid) ? ENOENT : EACCES;
		PROC_UNLOCK(p);
		sx_sunlock(&proctree_lock);
		return (error);
	}
	if (flavor == D_PROC_PIDPATHINFO) {
		if ((vp = p->p_textvp) != NULL)
			vref(vp);
	} else
		darwin_pinfo_fill(p, &pi);
	/*
	 * Not held: it may be exiting, which no longer waits for a hold.
	 * proctree_lock keeps p from being reaped and used again.
	 */
	PROC_UNLOCK(p);
	/* the process control bits (PROC_FLAG_PC_*), kept by darwin.ko */
	pcf = (uint32_t)darwin_pdata_pcontrol(p, 0, 0) << D_PROC_FLAG_PC_SHIFT;
	/* and the executable's LC_UUID, kept from exec */
	if (flavor != D_PROC_PIDPATHINFO)
		darwin_pdata_uuid(p, pi.uniq.p_uuid);
	if (flavor == D_PROC_PIDCOALITIONINFO) {
		struct darwin_proc_pidcoalitioninfo pci;

		memset(&pci, 0, sizeof(pci));
		darwin_coal_ids(p, pci.coalition_id);
		sx_sunlock(&proctree_lock);
		error = copyout(&pci, ubuf, sizeof(pci));
		if (error == 0)
			td->td_retval[0] = sizeof(pci);
		return (error);
	}
	sx_sunlock(&proctree_lock);

	switch (flavor) {
	case D_PROC_PIDPATHINFO:
		if (vp == NULL)
			return (ESRCH);
		error = vn_fullpath(vp, &path, &freepath);
		vrele(vp);
		if (error != 0)
			return (error);
		buf = malloc(D_MAXPATHLEN, M_TEMP, M_WAITOK | M_ZERO);
		if (strlcpy(buf, darwin_path_view(path), D_MAXPATHLEN) >=
		    D_MAXPATHLEN)
			error = ENAMETOOLONG;
		free(freepath, M_TEMP);
		if (error == 0)
			error = copyout(buf, ubuf, strlen(buf) + 1);
		free(buf, M_TEMP);
		/* xnu returns 0 here (libproc's proc_pidpath() measures it) */
		return (error);
	case D_PROC_PIDT_SHORTBSDINFO:
		memset(&sh, 0, sizeof(sh));
		sh.pbsi_pid = pi.bsd.pbi_pid;
		sh.pbsi_ppid = pi.bsd.pbi_ppid;
		sh.pbsi_pgid = pi.bsd.pbi_pgid;
		sh.pbsi_status = pi.bsd.pbi_status;
		strlcpy(sh.pbsi_comm, pi.bsd.pbi_comm, sizeof(sh.pbsi_comm));
		/* no session-leader or tty bits in the short form */
		sh.pbsi_flags = (pi.bsd.pbi_flags & ~(D_PROC_FLAG_SLEADER |
		    D_PROC_FLAG_CTTY)) | pcf;
		sh.pbsi_uid = pi.bsd.pbi_uid;
		sh.pbsi_gid = pi.bsd.pbi_gid;
		sh.pbsi_ruid = pi.bsd.pbi_ruid;
		sh.pbsi_rgid = pi.bsd.pbi_rgid;
		sh.pbsi_svuid = pi.bsd.pbi_svuid;
		sh.pbsi_svgid = pi.bsd.pbi_svgid;
		error = copyout(&sh, ubuf, sizeof(sh));
		break;
	case D_PROC_PIDTBSDINFO:
		pi.bsd.pbi_flags |= pcf;
		error = copyout(&pi.bsd, ubuf, sizeof(pi.bsd));
		break;
	case D_PROC_PIDUNIQIDENTIFIERINFO:
		error = copyout(&pi.uniq, ubuf, sizeof(pi.uniq));
		break;
	case D_PROC_PIDT_BSDINFOWITHUNIQID:
		pi.bsd.pbi_flags |= pcf;
		error = copyout(&pi, ubuf, sizeof(pi));
		break;
	}
	if (error == 0)
		td->td_retval[0] = size;
	return (error);
}

static int
darwin_listpids(struct thread *td, uint32_t type, uint32_t typeinfo,
    void *ubuf, uint32_t bufsize)
{
	struct proc *p;
	struct session *s;
	struct tty *tp;
	uint32_t n = 0, want;
	int *kbuf, error, skip;

	if (ubuf == NULL) {
		td->td_retval[0] = (nprocs + 20) * sizeof(int);
		return (0);
	}
	if (bufsize < sizeof(int))
		return (ENOMEM);
	want = MIN(bufsize / sizeof(int), (uint32_t)nprocs + 20);
	kbuf = malloc(want * sizeof(int), M_TEMP, M_WAITOK | M_ZERO);
	/* process 1 from the Apple root is its launchd */
	if (type == D_PROC_PPID_ONLY)
		typeinfo = (uint32_t)darwin_apple_pid_in(td, (pid_t)typeinfo);

	sx_slock(&proctree_lock);
	sx_slock(&allproc_lock);
	FOREACH_PROC_IN_SYSTEM(p) {
		if (n >= want)
			break;
		PROC_LOCK(p);
		if (p->p_state == PRS_NEW) {
			PROC_UNLOCK(p);
			continue;
		}
		/* only those the caller may see: a jail's own, for the
		 * Apple root (not the host's) */
		if (p_cansee(td, p) != 0) {
			PROC_UNLOCK(p);
			continue;
		}
		skip = 0;
		switch (type) {
		case D_PROC_ALL_PIDS:
			break;
		case D_PROC_PGRP_ONLY:
			skip = p->p_pgrp == NULL ||
			    p->p_pgrp->pg_id != (pid_t)typeinfo;
			break;
		case D_PROC_PPID_ONLY:
			skip = (p->p_pptr == NULL ||
			    p->p_pptr->p_pid != (pid_t)typeinfo) &&
			    ((p->p_flag & P_TRACED) == 0 ||
			    p->p_oppid != (pid_t)typeinfo);
			break;
		case D_PROC_TTY_ONLY:
			skip = 1;
			if ((p->p_flag & P_CONTROLT) != 0 && p->p_pgrp != NULL &&
			    (s = p->p_pgrp->pg_session) != NULL &&
			    (tp = s->s_ttyp) != NULL &&
			    (uint32_t)tty_udev(tp) == typeinfo)
				skip = 0;
			break;
		case D_PROC_UID_ONLY:
			skip = p->p_ucred == NULL ||
			    p->p_ucred->cr_uid != (uid_t)typeinfo;
			break;
		case D_PROC_RUID_ONLY:
			skip = p->p_ucred == NULL ||
			    p->p_ucred->cr_ruid != (uid_t)typeinfo;
			break;
		default:		/* KDBG_ONLY: no kdebug marks here */
			skip = 1;
			break;
		}
		/*
		 * The pid as proc_pidinfo reports it (pbi_pid): 1 for the
		 * Apple root's launchd.  sysmond lists pids, asks each for
		 * PROC_PIDT_BSDINFOWITHUNIQID and asserts that pbi_pid is the
		 * pid it asked for; launchd's real pid came back as 1, and
		 * sysmond trapped.
		 */
		if (!skip)
			kbuf[n++] = darwin_apple_pid(p);
		PROC_UNLOCK(p);
	}
	sx_sunlock(&allproc_lock);
	sx_sunlock(&proctree_lock);

	error = copyout(kbuf, ubuf, n * sizeof(int));
	if (error == 0)
		td->td_retval[0] = n * sizeof(int);
	free(kbuf, M_TEMP);
	return (error);
}

static int
darwin_terminate(struct thread *td, int pid)
{
	struct proc *p;
	int error;

	if (pid <= 0)
		return (EINVAL);
	if ((p = pfind(pid)) == NULL)
		return (ESRCH);
	if ((error = p_cansignal(td, p, SIGKILL)) != 0 || p == td->td_proc) {
		PROC_UNLOCK(p);
		return (error != 0 ? error : EPERM);
	}
	kern_psignal(p, SIGTERM);
	PROC_UNLOCK(p);
	td->td_retval[0] = SIGTERM;
	return (0);
}

static int
darwin_dirtycontrol(struct thread *td, int pid, int flavor, uint32_t pcontrol)
{
	struct proc *p;
	uint32_t d, set;
	int self, child, error = 0;
	bool held;

	/*
	 * p isn't held, as it may be exiting: proctree_lock keeps it from
	 * being reaped and used again.
	 */
	sx_slock(&proctree_lock);
	p = flavor == D_PROC_DIRTYCONTROL_GET ? pfind_any(pid) : pfind(pid);
	if (p == NULL) {
		sx_sunlock(&proctree_lock);
		return (ESRCH);
	}
	self = p == td->td_proc;
	child = p->p_pptr == td->td_proc;
	switch (flavor) {
	case D_PROC_DIRTYCONTROL_TRACK:
		if (!self && !child && td->td_ucred->cr_uid != 0)
			error = EPERM;
		break;
	case D_PROC_DIRTYCONTROL_SET:
	case D_PROC_DIRTYCONTROL_CLEAR:
		error = p_cansignal(td, p, SIGKILL);
		break;
	case D_PROC_DIRTYCONTROL_GET:
		break;
	default:
		error = EINVAL;
		break;
	}
	/*
	 * A change makes a record for p, which must not come after its exit
	 * has cleared it: held, a process that isn't exiting yet waits.
	 */
	held = (p->p_flag & P_WEXIT) == 0;
	if (held)
		_PHOLD(p);
	else if (error == 0 && flavor != D_PROC_DIRTYCONTROL_GET)
		error = ESRCH;
	PROC_UNLOCK(p);
	if (error != 0)
		goto out;

	switch (flavor) {
	case D_PROC_DIRTYCONTROL_TRACK:
		/* memorystatus_dirty_track */
		if (pcontrol & ~(D_PROC_DIRTY_TRACK | D_PROC_DIRTY_ALLOW_IDLE_EXIT |
		    D_PROC_DIRTY_DEFER | D_PROC_DIRTY_LAUNCH_IN_PROGRESS |
		    D_PROC_DIRTY_DEFER_ALWAYS)) {
			error = EINVAL;
			break;
		}
		set = 0;
		if (pcontrol & D_PROC_DIRTY_TRACK)
			set |= D_P_DIRTY_TRACK;
		if (pcontrol & D_PROC_DIRTY_ALLOW_IDLE_EXIT)
			set |= D_P_DIRTY_ALLOW_IDLE_EXIT;
		if (pcontrol & D_PROC_DIRTY_DEFER)
			set |= D_P_DIRTY_DEFER;
		if (pcontrol & D_PROC_DIRTY_DEFER_ALWAYS)
			set |= D_P_DIRTY_DEFER_ALWAYS;
		if (pcontrol & D_PROC_DIRTY_LAUNCH_IN_PROGRESS)
			set |= D_P_DIRTY_LAUNCH_IN_PROGRESS;
		(void)darwin_pdata_dirty(p, set, D_P_DIRTY_TRACK |
		    D_P_DIRTY_ALLOW_IDLE_EXIT | D_P_DIRTY_DEFER |
		    D_P_DIRTY_DEFER_ALWAYS | D_P_DIRTY_LAUNCH_IN_PROGRESS);
		break;
	case D_PROC_DIRTYCONTROL_SET:
		/* memorystatus_dirty_set: only a tracked process */
		d = darwin_pdata_dirty(p, 0, 0);
		if ((d & D_P_DIRTY_TRACK) == 0) {
			error = EINVAL;
			break;
		}
		set = self ? D_P_DIRTY : D_P_DIRTY_SHUTDOWN;
		(void)darwin_pdata_dirty(p, pcontrol ? set : 0,
		    pcontrol ? 0 : set);
		break;
	case D_PROC_DIRTYCONTROL_GET:
		d = darwin_pdata_dirty(p, 0, 0);
		set = 0;
		if (d & D_P_DIRTY_TRACK)
			set |= D_PROC_DIRTY_TRACKED;
		if (d & D_P_DIRTY_ALLOW_IDLE_EXIT)
			set |= D_PROC_DIRTY_ALLOWS_IDLE_EXIT;
		if (d & D_P_DIRTY_IS_DIRTY)
			set |= D_PROC_DIRTY_IS_DIRTY;
		if (d & D_P_DIRTY_LAUNCH_IN_PROGRESS)
			set |= D_PROC_DIRTY_LAUNCH_IS_IN_PROGRESS;
		td->td_retval[0] = set;
		break;
	case D_PROC_DIRTYCONTROL_CLEAR:
		/* memorystatus_dirty_clear: launch-in-progress only */
		if (pcontrol & ~D_PROC_DIRTY_LAUNCH_IN_PROGRESS) {
			error = EINVAL;
			break;
		}
		if (pcontrol)
			(void)darwin_pdata_dirty(p, 0,
			    D_P_DIRTY_LAUNCH_IN_PROGRESS);
		break;
	}
out:
	if (held)
		PRELE(p);
	sx_sunlock(&proctree_lock);
	return (error);
}

static int
darwin_setcontrol(struct thread *td, int pid, int flavor, uint64_t arg,
    void *ubuf, uint32_t bufsize)
{
	char name[D_MAXTHREADNAMESIZE];
	int error;

	if (pid != td->td_proc->p_pid)
		return (EINVAL);
	switch (flavor) {
	case D_PROC_SELFSET_PCONTROL:
		if (arg > D_P_PCMAX)
			return (EINVAL);
		(void)darwin_pdata_pcontrol(td->td_proc, 1, (int)arg);
		return (0);
	case D_PROC_SELFSET_THREADNAME:
		if (bufsize > D_MAXTHREADNAMESIZE - 1)
			return (ENAMETOOLONG);
		memset(name, 0, sizeof(name));
		if ((error = copyin(ubuf, name, bufsize)) != 0)
			return (error);
		thread_lock(td);
		strlcpy(td->td_name, name, sizeof(td->td_name));
		thread_unlock(td);
		return (0);
	case D_PROC_SELFSET_VMRSRCOWNER:
	case D_PROC_SELFSET_DELAYIDLESLEEP:
		return (0);	/* nothing here acts on them */
	default:
		return (ENOTSUP);
	}
}

/* A time as mach_absolute_time() counts it (freq ticks a second). */
static uint64_t
darwin_tv_abs(const struct timeval *tv, uint64_t freq)
{

	return ((uint64_t)tv->tv_sec * freq +
	    (uint64_t)tv->tv_usec * freq / 1000000);
}

/*
 * proc_pid_rusage(pid, flavor, buffer): xnu proc_pid_rusage() and
 * gather_rusage_info(), with what FreeBSD keeps (see the top).
 */
static int
darwin_pid_rusage(struct thread *td, int pid, int flavor, void *ubuf)
{
	struct darwin_rusage_info *ri;
	struct rusage ru, cru;
	struct timeval ut, st, cut, cst, now, start;
	struct vmspace *vm;
	struct proc *p;
	uint64_t freq, cnt;
	int error, zombie;
	bool held;

	if (flavor < 0 || flavor >= (int)nitems(darwin_rusage_size))
		return (EINVAL);
	if ((p = pfind_any(pid)) == NULL)
		return (ESRCH);
	if ((error = darwin_same_user(td, p)) != 0) {
		PROC_UNLOCK(p);
		return (error);
	}
	zombie = p->p_state == PRS_ZOMBIE;
	PROC_STATLOCK(p);
	if (zombie) {
		ru = p->p_ru;
		calcru(p, &ut, &st);
	} else {
		rufetch(p, &ru);
		calcru(p, &ut, &st);
	}
	PROC_STATUNLOCK(p);
	cru = p->p_stats->p_cru;
	calccru(p, &cut, &cst);
	start = p->p_stats->p_start;
	/* an exiting process can't be held, and its memory is going */
	held = (p->p_flag & P_WEXIT) == 0;
	if (held)
		_PHOLD(p);
	PROC_UNLOCK(p);

	ri = malloc(sizeof(*ri), M_TEMP, M_WAITOK | M_ZERO);
	freq = MACH_ABSTIME_HZ;
	cnt = mach_abstime_now();
	getmicrouptime(&now);
	ri->ri_user_time = darwin_tv_abs(&ut, freq);
	ri->ri_system_time = darwin_tv_abs(&st, freq);
	ri->ri_pageins = ru.ru_majflt;
	/* the start as mach_absolute_time() read it then */
	timevalsub(&now, &start);
	ri->ri_proc_start_abstime = cnt - MIN(cnt, darwin_tv_abs(&now, freq));
	if (zombie)
		ri->ri_proc_exit_abstime = cnt;
	ri->ri_child_user_time = darwin_tv_abs(&cut, freq);
	ri->ri_child_system_time = darwin_tv_abs(&cst, freq);
	ri->ri_child_pageins = cru.ru_majflt;
	ri->ri_lifetime_max_phys_footprint = (uint64_t)ru.ru_maxrss * 1024;
	if (held && (vm = vmspace_acquire_ref(p)) != NULL) {
		ri->ri_resident_size = ptoa((uint64_t)vmspace_resident_count(vm));
		ri->ri_phys_footprint = ri->ri_resident_size;
		ri->ri_wired_size =
		    ptoa((uint64_t)pmap_wired_count(vmspace_pmap(vm)));
		vmspace_free(vm);
	}
	if (held)
		PRELE(p);
	error = copyout(ri, ubuf, darwin_rusage_size[flavor]);
	free(ri, M_TEMP);
	return (error);
}

int
darwin_procinfo(struct thread *td, void *argp)
{
	register_t *a = argp;
	int callnum = (int)a[0], pid = (int)a[1], flavor = (int)a[2];
	uint64_t arg = (uint64_t)a[3];
	void *ubuf = (void *)a[4];
	uint32_t bufsize = (uint32_t)a[5];

	/* the Apple root's process 1 is its launchd (darwin_apple.c) */
	pid = darwin_apple_pid_in(td, pid);
	switch (callnum) {
	case D_CALL_LISTPIDS:
		/*
		 * The first argument is the list's type, not a pid: mapped as
		 * one, PROC_ALL_PIDS (1) became launchd's pid, a type there is
		 * none of, and every process list came back empty (sysmond
		 * sorted none and trapped on its assertion).
		 */
		return (darwin_listpids(td, (uint32_t)a[1], (uint32_t)flavor,
		    ubuf, bufsize));
	case D_CALL_PIDINFO:
		return (darwin_pidinfo(td, darwin_apple_pid_in(td, pid), flavor,
		    arg, ubuf, bufsize));
	case D_CALL_SETCONTROL:
		return (darwin_setcontrol(td, pid, flavor, arg, ubuf, bufsize));
	case D_CALL_TERMINATE:
		return (darwin_terminate(td, darwin_apple_pid_in(td, pid)));
	case D_CALL_DIRTYCONTROL:
		return (darwin_dirtycontrol(td, darwin_apple_pid_in(td, pid),
		    flavor, (uint32_t)arg));
	case D_CALL_PIDRUSAGE:
		return (darwin_pid_rusage(td, pid, flavor, ubuf));
	case D_CALL_SET_DYLD_IMAGES:
		/* the caller's own; my choice: EINVAL for another or none */
		if (pid != td->td_proc->p_pid || ubuf == NULL || bufsize == 0)
			return (EINVAL);
		darwin_pdata_set_dyld_info(td->td_proc, (uint64_t)ubuf,
		    bufsize);
		return (0);
	default:
		DARWIN_DPRINTF("pid %d: proc_info call %d pid %d flavor %d not "
		    "supported\n", td->td_proc->p_pid, callnum, pid, flavor);
		return (ENOTSUP);
	}
}
