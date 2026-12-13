/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * memorystatus_control (440), xnu bsd/kern/kern_memorystatus.c, as a macOS
 * arm64 kernel answers it (CONFIG_MEMORYSTATUS and CONFIG_JETSAM, no
 * CONFIG_FREEZE), with no jetsam acting on what it keeps.  Per process
 * (struct darwin_memstat in its darwin_pdata, kept across exec as xnu's
 * p_memstat_*): the priority band, requested and by assertion, the user
 * data, the active and inactive memory limits and whether each is fatal,
 * the managed and elevated-inactive flags and the relaunch behavior; set
 * by posix_spawn's jetsam attributes and the SET commands, read back by the
 * GET ones and the priority list.  Nothing is killed, limited, frozen or
 * aged, and memory pressure is never reported.
 *
 *  - Defaults as xnu's with no system-wide task limit (max_task_footprint
 *    0, as on macOS): JETSAM_PRIORITY_DEFAULT, no limits (read back as -1,
 *    and INT32_MAX from CONVERT_MEMLIMIT_MB).  The Apple root's launchd is
 *    INTERNAL, as xnu's initproc: JETSAM_PRIORITY_INTERNAL, not in the
 *    priority list, its priority not settable (EPERM).  A fork starts from
 *    the defaults, as xnu's forkproc.
 *  - Root only, as xnu for a caller without the memorystatus entitlement
 *    (entitlements aren't parsed).  A process the caller can't see
 *    (p_cansee: another jail) is ESRCH.  Pid 1 from the Apple root is its
 *    launchd.
 *  - A process that is exiting, a zombie or not a Darwin process reads as
 *    the defaults; setting one is ESRCH.
 *  - The priority list (pid 0) has the live Darwin processes the caller can
 *    see, by priority, as xnu walks its bands from the idle one up.
 *  - Effective priority as xnu's memorystatus_set_priority: -1 is the
 *    default; 1-20 (reserved for the kernel's aging bands) and -2 (idle
 *    head) are idle; an assertion's priority holds while the process is
 *    dirty-tracked and dirty or can't idle exit; an elevated-inactive
 *    process going below JETSAM_PRIORITY_ELEVATED_INACTIVE stays there.
 *    No aging bands.
 *  - Commands xnu builds for macOS arm64 that need what isn't here are
 *    EINVAL, as xnu's for an unknown one: the jetsam snapshot, memlimit
 *    excess, zprint, kill counts, coalition swappability, the freezer's.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/mutex.h>
#include <sys/proc.h>
#include <sys/sx.h>
#include <sys/sysent.h>

#include <compat/darwin/darwin.h>

static MALLOC_DEFINE(M_DARWIN_MEMSTAT, "darwin_memstat",
    "Darwin memorystatus lists");

/* bsd/sys/kern_memorystatus.h */
#define	D_MSC_GET_PRIORITY_LIST		1
#define	D_MSC_SET_PRIORITY_PROPERTIES	2
#define	D_MSC_GET_PRESSURE_STATUS	4
#define	D_MSC_SET_JETSAM_HIGH_WATER_MARK 5
#define	D_MSC_SET_JETSAM_TASK_LIMIT	6
#define	D_MSC_SET_MEMLIMIT_PROPERTIES	7
#define	D_MSC_GET_MEMLIMIT_PROPERTIES	8
#define	D_MSC_PRIVILEGED_LISTENER_ENABLE 9
#define	D_MSC_PRIVILEGED_LISTENER_DISABLE 10
#define	D_MSC_LENIENT_MODE_ENABLE	11
#define	D_MSC_LENIENT_MODE_DISABLE	12
#define	D_MSC_ELEVATED_INACTIVE_ENABLE	14
#define	D_MSC_ELEVATED_INACTIVE_DISABLE	15
#define	D_MSC_SET_PROCESS_IS_MANAGED	16
#define	D_MSC_GET_PROCESS_IS_MANAGED	17
#define	D_MSC_GET_LENIENT_MODE		21
#define	D_MSC_CONVERT_MEMLIMIT_MB	28
#define	D_MSC_GET_PRIORITY_LIST_V2	35
#define	D_MSC_REARM_MEMLIMIT		36
#define	D_MSC_GRP_SET_PROPERTIES	100

#define	D_MS_BUFFERSIZE_MAX		65536
#define	D_MS_FLAGS_GRP_SET_PRIORITY	0x8
#define	D_MS_FLAGS_GRP_SET_PROBABILITY	0x10
#define	D_MS_SET_PRIORITY_ASSERTION	0x1
#define	D_MS_MEMLIMIT_ATTR_FATAL	0x1
#define	D_MS_MPE_VERSION_1		1

#define	D_JETSAM_PRIORITY_IDLE_HEAD	(-2)
#define	D_JETSAM_PRIORITY_IDLE		0
#define	D_JETSAM_PRIORITY_AGING_BAND2	20
#define	D_JETSAM_PRIORITY_ELEVATED_INACTIVE 40
#define	D_JETSAM_PRIORITY_FREEZER	75
#define	D_JETSAM_PRIORITY_DEFAULT	180
#define	D_JETSAM_PRIORITY_MAX		210
#define	D_JETSAM_PRIORITY_INTERNAL	999

/* p_memstat_state */
#define	D_PMS_PRIORITYUPDATED		0x00000080
#define	D_PMS_MANAGED			0x00000800
#define	D_PMS_INTERNAL			0x00001000
#define	D_PMS_MEMLIMIT_ACTIVE_FATAL	0x00004000
#define	D_PMS_MEMLIMIT_INACTIVE_FATAL	0x00008000
#define	D_PMS_USE_ELEVATED_INACTIVE	0x00010000
#define	D_PMS_PRIORITY_ASSERTION	0x00020000

/* memorystatus_proc_state_t */
#define	D_KMS_TRACKED			0x008
#define	D_KMS_SUPPORTS_IDLE_EXIT	0x010
#define	D_KMS_DIRTY			0x020
#define	D_KMS_ASSERTION			0x040
#define	D_KMS_ACTIVE			0x080
#define	D_KMS_RELAUNCH_SHIFT		8	/* P_MEMSTAT_RELAUNCH_* << 8 */

/* P_DIRTY_* (bsd/sys/proc.h), as darwin_procinfo.c keeps them */
#define	D_P_DIRTY_TRACK			0x1
#define	D_P_DIRTY_ALLOW_IDLE_EXIT	0x2
#define	D_P_DIRTY_IS_DIRTY		(0x8 | 0x10)

/* posix_spawn's psa_jetsam_flags (bsd/sys/spawn_internal.h) */
#define	D_PSA_JETSAM_SET		0x8000
#define	D_PSA_JETSAM_USE_EFFECTIVE	0x01
#define	D_PSA_JETSAM_HIWATER_BACKGROUND	0x02
#define	D_PSA_JETSAM_ACTIVE_FATAL	0x04
#define	D_PSA_JETSAM_INACTIVE_FATAL	0x08
#define	D_PSA_JETSAM_RELAUNCH_MASK	0x30

struct d_ms_entry {			/* memorystatus_priority_entry_t */
	int32_t		pid;
	int32_t		priority;
	uint64_t	user_data;
	int32_t		limit;
	uint32_t	state;
};
CTASSERT(sizeof(struct d_ms_entry) == 24);

struct d_ms_entry_v2 {			/* memorystatus_priority_entry_v2_t */
	struct d_ms_entry e;
	uint64_t	priority_start_mtime;
	uint8_t		reserved[96];
};
CTASSERT(sizeof(struct d_ms_entry_v2) == 128);

struct d_ms_priority_props {		/* memorystatus_priority_properties_t */
	int32_t		priority;
	uint64_t	user_data;
};
CTASSERT(sizeof(struct d_ms_priority_props) == 16);

struct d_ms_memlimit_props {		/* memorystatus_memlimit_properties_t */
	int32_t		active;
	uint32_t	active_attr;
	int32_t		inactive;
	uint32_t	inactive_attr;
};

struct d_ms_memlimit_props2 {		/* ..._properties2_t */
	struct d_ms_memlimit_props v1;
	uint32_t	increase;
	uint32_t	increase_bytes;
};

struct d_ms_props_entry {		/* memorystatus_properties_entry_v1_t */
	int32_t		version;
	int32_t		pid;
	int32_t		priority;
	int32_t		use_probability;
	uint64_t	user_data;
	int32_t		limit;
	uint32_t	state;
	char		proc_name[17];
	char		pad[3];
};
CTASSERT(sizeof(struct d_ms_props_entry) == 56);

static bool darwin_ms_lenient;	/* aggressive jetsam's lenient mode */

void
darwin_memstat_default(struct proc *p, struct darwin_memstat *ms)
{

	memset(ms, 0, sizeof(*ms));
	ms->priority = ms->requested = D_JETSAM_PRIORITY_DEFAULT;
	if (p != NULL && darwin_apple_pid(p) == 1 && darwin_proc_apple(p)) {
		ms->priority = ms->requested = D_JETSAM_PRIORITY_INTERNAL;
		ms->state = D_PMS_INTERNAL;
	}
	ms->limit_active = ms->limit_inactive = -1;
}

/* ---- state, as xnu's _memstat_* predicates ---- */

static bool
ms_tracked(uint32_t dirty)
{

	return ((dirty & D_P_DIRTY_TRACK) != 0);
}

static bool
ms_dirty(uint32_t dirty)
{

	return ((dirty & D_P_DIRTY_IS_DIRTY) != 0);
}

static bool
ms_can_idle_exit(uint32_t dirty)
{

	return (ms_tracked(dirty) && (dirty & D_P_DIRTY_ALLOW_IDLE_EXIT) != 0);
}

/* memstat_proc_is_active_locked */
static bool
ms_active(const struct darwin_memstat *ms, uint32_t dirty)
{

	if ((ms->state & D_PMS_USE_ELEVATED_INACTIVE) != 0 &&
	    (ms->priority == D_JETSAM_PRIORITY_ELEVATED_INACTIVE ||
	    ms->priority == D_JETSAM_PRIORITY_FREEZER))
		return (ms->priority == D_JETSAM_PRIORITY_ELEVATED_INACTIVE);
	if (ms_tracked(dirty))
		return (ms_dirty(dirty) || (ms_can_idle_exit(dirty) &&
		    ms->priority > D_JETSAM_PRIORITY_IDLE));
	if ((ms->state & D_PMS_MANAGED) != 0)
		return ((ms->state & D_PMS_PRIORITY_ASSERTION) != 0);
	return (ms->priority > D_JETSAM_PRIORITY_IDLE);
}

/* _memstat_build_state */
static uint32_t
ms_build_state(const struct darwin_memstat *ms, uint32_t dirty)
{
	uint32_t st = 0;

	if ((ms->state & D_PMS_PRIORITY_ASSERTION) != 0)
		st |= D_KMS_ASSERTION;
	if (ms_tracked(dirty))
		st |= D_KMS_TRACKED;
	if (ms_can_idle_exit(dirty))
		st |= D_KMS_SUPPORTS_IDLE_EXIT;
	if (ms_dirty(dirty))
		st |= D_KMS_DIRTY;
	if (ms_active(ms, dirty))
		st |= D_KMS_ACTIVE;
	st |= (ms->relaunch & 0x7) << D_KMS_RELAUNCH_SHIFT;
	return (st);
}

/* A limit as xnu reads one back: none (<= 0) is -1, LEDGER_LIMIT_INFINITY. */
static int32_t
ms_limit(int32_t limit)
{

	return (limit > 0 ? limit : -1);
}

/* ---- the process a pid names ---- */

/*
 * The process pid names, the pid it has in the caller's view, and whether
 * it is live: a Darwin process not exiting, held then (PRELE when done).
 * Others aren't held, and p must not be used for them.
 */
static int
ms_proc(struct thread *td, pid_t pid, bool zombies, struct proc **pp,
    pid_t *vpid, bool *live)
{
	struct proc *p;

	pid = darwin_apple_pid_in(td, pid);
	if (pid <= 0)
		return (ESRCH);
	if ((p = zombies ? pfind_any(pid) : pfind(pid)) == NULL)
		return (ESRCH);
	if (p_cansee(td, p) != 0) {
		PROC_UNLOCK(p);
		return (ESRCH);
	}
	*vpid = darwin_apple_pid(p);
	*live = p->p_state == PRS_NORMAL && (p->p_flag & P_WEXIT) == 0 &&
	    p->p_sysent == &darwin_sysvec;
	if (*live)
		_PHOLD(p);
	PROC_UNLOCK(p);
	*pp = *live ? p : NULL;
	return (0);
}

/* fn on the state of the live process pid; ESRCH for any other. */
static int
ms_update(struct thread *td, pid_t pid, darwin_memstat_fn *fn, void *arg)
{
	struct proc *p;
	pid_t vpid;
	bool live;
	int error;

	if ((error = ms_proc(td, pid, false, &p, &vpid, &live)) != 0)
		return (error);
	if (!live)
		return (ESRCH);
	error = darwin_pdata_memstat(p, fn, arg);
	PRELE(p);
	return (error);
}

struct ms_snap {
	struct darwin_memstat ms;
	uint32_t	dirty;
};

static int
ms_snap_fn(struct darwin_memstat *ms, uint32_t dirty, void *arg)
{
	struct ms_snap *s = arg;

	s->ms = *ms;
	s->dirty = dirty;
	return (0);
}

/*
 * The state of the process pid, live or not (a zombie too if zombies), and
 * its pid as the caller sees it.
 */
static int
ms_get(struct thread *td, pid_t pid, bool zombies, struct ms_snap *s,
    pid_t *vpid)
{
	struct proc *p;
	bool live;
	int error;

	if ((error = ms_proc(td, pid, zombies, &p, vpid, &live)) != 0)
		return (error);
	if (!live) {
		darwin_memstat_default(NULL, &s->ms);
		s->dirty = 0;
		return (0);
	}
	error = darwin_pdata_memstat(p, ms_snap_fn, s);
	PRELE(p);
	return (error);
}

static void
ms_entry(const struct ms_snap *s, pid_t vpid, struct d_ms_entry *e)
{
	const struct darwin_memstat *ms = &s->ms;

	memset(e, 0, sizeof(*e));
	e->pid = vpid;
	e->priority = ms->priority;
	e->user_data = ms->user_data;
	e->limit = ms_limit(ms_active(ms, s->dirty) ? ms->limit_active :
	    ms->limit_inactive);
	e->state = ms_build_state(ms, s->dirty);
}

/* ---- priority ---- */

/* memstat_update_priority_locked, without aging */
static void
ms_set_effective(struct darwin_memstat *ms, uint32_t dirty, int32_t priority)
{

	if ((ms->state & D_PMS_USE_ELEVATED_INACTIVE) != 0 &&
	    priority < D_JETSAM_PRIORITY_ELEVATED_INACTIVE && !ms_dirty(dirty))
		priority = D_JETSAM_PRIORITY_ELEVATED_INACTIVE;
	ms->priority = priority;
}

/* priority as memorystatus_set_priority takes it; -3 for an invalid one */
static int32_t
ms_priority_in(int32_t priority)
{

	if (priority == -1)
		return (D_JETSAM_PRIORITY_DEFAULT);
	if (priority == D_JETSAM_PRIORITY_IDLE_HEAD ||
	    (priority > D_JETSAM_PRIORITY_IDLE &&
	    priority <= D_JETSAM_PRIORITY_AGING_BAND2))
		return (D_JETSAM_PRIORITY_IDLE);
	if (priority < 0 || priority > D_JETSAM_PRIORITY_MAX)
		return (-3);
	return (priority);
}

struct ms_prio_args {
	int32_t		priority;	/* from ms_priority_in */
	uint64_t	user_data;
	bool		assertion;
	bool		effective;	/* only if not set before (spawn) */
	bool		keep_user_data;
};

/* memorystatus_set_priority */
static int
ms_set_priority_fn(struct darwin_memstat *ms, uint32_t dirty, void *arg)
{
	struct ms_prio_args *a = arg;
	int32_t priority = a->priority;

	if ((ms->state & D_PMS_INTERNAL) != 0)
		return (EPERM);
	if (a->assertion && (ms->state & D_PMS_MANAGED) == 0)
		return (EPERM);
	if (a->effective && (ms->state & D_PMS_PRIORITYUPDATED) != 0)
		return (EALREADY);
	ms->state |= D_PMS_PRIORITYUPDATED;
	if (!a->keep_user_data)
		ms->user_data = a->user_data;
	if (a->assertion) {
		if (priority != D_JETSAM_PRIORITY_IDLE) {
			ms->state |= D_PMS_PRIORITY_ASSERTION;
			ms->assertion = priority;
		} else
			ms->state &= ~D_PMS_PRIORITY_ASSERTION;
		if (ms_tracked(dirty) &&
		    (ms_dirty(dirty) || !ms_can_idle_exit(dirty)))
			priority = MAX(ms->assertion, ms->requested);
	} else
		ms->requested = priority;
	ms_set_effective(ms, dirty, priority);
	return (0);
}

/* ---- limits ---- */

struct ms_limit_args {
	int32_t		active, inactive;
	bool		active_fatal, inactive_fatal;
};

/* memstat_set_memlimits_locked, with no default task limit */
static int
ms_set_limits_fn(struct darwin_memstat *ms, uint32_t dirty __unused,
    void *arg)
{
	struct ms_limit_args *a = arg;

	ms->limit_active = a->active > 0 ? a->active : -1;
	ms->limit_inactive = a->inactive > 0 ? a->inactive : -1;
	ms->state &= ~(D_PMS_MEMLIMIT_ACTIVE_FATAL |
	    D_PMS_MEMLIMIT_INACTIVE_FATAL);
	if (a->active_fatal)
		ms->state |= D_PMS_MEMLIMIT_ACTIVE_FATAL;
	if (a->inactive_fatal)
		ms->state |= D_PMS_MEMLIMIT_INACTIVE_FATAL;
	return (0);
}

/* ---- flags ---- */

struct ms_flag_args {
	uint32_t	flag;		/* a D_PMS_* */
	bool		set;
};

static int
ms_flag_fn(struct darwin_memstat *ms, uint32_t dirty, void *arg)
{
	struct ms_flag_args *a = arg;

	if (a->set)
		ms->state |= a->flag;
	else
		ms->state &= ~a->flag;
	if (a->flag == D_PMS_USE_ELEVATED_INACTIVE) {
		/* memstat_update_inactive_priority: effective now */
		if (a->set)
			ms_set_effective(ms, dirty, ms->priority);
		else if (ms->priority == D_JETSAM_PRIORITY_ELEVATED_INACTIVE &&
		    ms->requested < D_JETSAM_PRIORITY_ELEVATED_INACTIVE)
			ms->priority = ms->requested;
	}
	return (0);
}

/* ---- posix_spawn ---- */

static int
ms_relaunch_fn(struct darwin_memstat *ms, uint32_t dirty __unused, void *arg)
{

	ms->relaunch = *(uint32_t *)arg;
	return (0);
}

/*
 * posix_spawn's jetsam attributes, for td's process before its exec (xnu
 * applies them to the new image; this state is kept across the exec).
 */
void
darwin_memstat_spawn(struct thread *td, uint16_t jetsam_flags,
    int32_t priority, int32_t limit_active, int32_t limit_inactive)
{
	struct proc *p = td->td_proc;
	struct ms_prio_args pa;
	struct ms_limit_args la;
	uint32_t relaunch;

	if ((jetsam_flags & D_PSA_JETSAM_SET) != 0) {
		memset(&pa, 0, sizeof(pa));
		pa.priority = ms_priority_in(priority);
		pa.effective = (jetsam_flags & D_PSA_JETSAM_USE_EFFECTIVE) != 0;
		if (pa.priority != -3)
			(void)darwin_pdata_memstat(p, ms_set_priority_fn, &pa);
		la.active = limit_active;
		la.inactive = limit_inactive;
		la.active_fatal = (jetsam_flags & D_PSA_JETSAM_ACTIVE_FATAL) != 0;
		la.inactive_fatal =
		    (jetsam_flags & D_PSA_JETSAM_INACTIVE_FATAL) != 0;
		if ((jetsam_flags & D_PSA_JETSAM_HIWATER_BACKGROUND) != 0) {
			la.active_fatal = true;
			la.inactive_fatal = false;
			la.active = -1;
		}
		(void)darwin_pdata_memstat(p, ms_set_limits_fn, &la);
	}
	switch (jetsam_flags & D_PSA_JETSAM_RELAUNCH_MASK) {
	case 0x10:
		relaunch = 0x1;		/* P_MEMSTAT_RELAUNCH_LOW */
		break;
	case 0x20:
		relaunch = 0x2;
		break;
	case 0x30:
		relaunch = 0x4;
		break;
	default:
		return;
	}
	(void)darwin_pdata_memstat(p, ms_relaunch_fn, &relaunch);
}

/* ---- commands ---- */

/*
 * GET_PRIORITY_LIST(_V2): one process's entry (pid != 0; the buffer's size
 * picks the entry's version, as xnu), or the list, by priority.  The size
 * the result takes in td_retval.
 */
static int
ms_priority_list(struct thread *td, pid_t pid, uint64_t buf, size_t bufsize,
    size_t esize)
{
	struct d_ms_entry_v2 *list, e2;
	struct ms_snap s;
	struct proc *p;
	pid_t *pids, vpid;
	int max, n, i, j, error;

	if (pid != 0) {
		if (buf == 0) {
			td->td_retval[0] = esize;
			return (0);
		}
		if (bufsize != sizeof(struct d_ms_entry) &&
		    bufsize != sizeof(struct d_ms_entry_v2))
			return (EINVAL);
		if ((error = ms_get(td, pid, true, &s, &vpid)) != 0)
			return (error);
		memset(&e2, 0, sizeof(e2));
		ms_entry(&s, vpid, &e2.e);
		if ((error = copyout(&e2, (void *)buf, bufsize)) == 0)
			td->td_retval[0] = esize;
		return (error);
	}

	/* the live Darwin processes the caller can see */
	max = nprocs + 32;
	pids = malloc(max * sizeof(*pids), M_DARWIN_MEMSTAT, M_WAITOK);
	n = 0;
	sx_slock(&allproc_lock);
	FOREACH_PROC_IN_SYSTEM(p) {
		if (n == max)
			break;
		PROC_LOCK(p);
		if (p->p_state == PRS_NORMAL && (p->p_flag & P_WEXIT) == 0 &&
		    p->p_sysent == &darwin_sysvec && p_cansee(td, p) == 0)
			pids[n++] = p->p_pid;
		PROC_UNLOCK(p);
	}
	sx_sunlock(&allproc_lock);
	list = malloc(MAX(n, 1) * sizeof(*list), M_DARWIN_MEMSTAT,
	    M_WAITOK | M_ZERO);
	for (i = j = 0; i < n; i++) {
		/* the real pid: not 1, which darwin_apple_pid_in would map */
		if (ms_get(td, pids[i], false, &s, &vpid) != 0 ||
		    (s.ms.state & D_PMS_INTERNAL) != 0)
			continue;
		ms_entry(&s, vpid, &list[j].e);
		j++;
	}
	n = j;
	/* by priority, stable (insertion sort: a few hundred at most) */
	for (i = 1; i < n; i++) {
		e2 = list[i];
		for (j = i; j > 0 && list[j - 1].e.priority > e2.e.priority;
		    j--)
			list[j] = list[j - 1];
		list[j] = e2;
	}
	error = 0;
	if (buf == 0)
		td->td_retval[0] = n * esize;
	else {
		n = MIN((size_t)n, bufsize / esize);
		for (i = 0; i < n && error == 0; i++)
			error = copyout(&list[i], (char *)buf + i * esize,
			    esize);
		if (error == 0)
			td->td_retval[0] = n * esize;
	}
	free(list, M_DARWIN_MEMSTAT);
	free(pids, M_DARWIN_MEMSTAT);
	return (error);
}

/* GRP_SET_PROPERTIES: priorities for a list of processes, or probabilities */
static int
ms_grp_set(struct thread *td, uint32_t flags, uint64_t buf, size_t size)
{
	struct d_ms_props_entry *t;
	struct ms_prio_args pa;
	size_t n, i;
	int error;

	if ((flags & (D_MS_FLAGS_GRP_SET_PRIORITY |
	    D_MS_FLAGS_GRP_SET_PROBABILITY)) == 0)
		return (EINVAL);
	if (buf == 0 || size == 0 || size % sizeof(*t) != 0)
		return (EINVAL);
	n = size / sizeof(*t);
	t = malloc(size, M_DARWIN_MEMSTAT, M_WAITOK);
	if ((error = copyin((void *)buf, t, size)) != 0)
		goto out;
	for (i = 0; i < n; i++)
		if (t[i].version != D_MS_MPE_VERSION_1 ||
		    ((flags & D_MS_FLAGS_GRP_SET_PRIORITY) != 0 &&
		    (t[i].priority < D_JETSAM_PRIORITY_IDLE ||
		    t[i].priority > D_JETSAM_PRIORITY_MAX))) {
			error = EINVAL;
			goto out;
		}
	/* probabilities steer the freezer and jetsam's order: nothing here */
	if ((flags & D_MS_FLAGS_GRP_SET_PRIORITY) != 0)
		for (i = 0; i < n; i++) {
			memset(&pa, 0, sizeof(pa));
			pa.priority = t[i].priority;
			pa.keep_user_data = true;
			/* a process gone or INTERNAL is skipped, as xnu */
			(void)ms_update(td, t[i].pid, ms_set_priority_fn, &pa);
		}
out:
	free(t, M_DARWIN_MEMSTAT);
	return (error);
}

static int
ms_get_limits(struct thread *td, pid_t pid, uint64_t buf, size_t size)
{
	struct d_ms_memlimit_props2 m;
	struct ms_snap s;
	pid_t vpid;
	int error;

	if (pid == 0 || buf == 0 || (size != sizeof(m.v1) && size != sizeof(m)))
		return (EINVAL);
	if ((error = ms_get(td, pid, false, &s, &vpid)) != 0)
		return (error);
	memset(&m, 0, sizeof(m));
	m.v1.active = ms_limit(s.ms.limit_active);
	if ((s.ms.state & D_PMS_MEMLIMIT_ACTIVE_FATAL) != 0)
		m.v1.active_attr = D_MS_MEMLIMIT_ATTR_FATAL;
	m.v1.inactive = ms_limit(s.ms.limit_inactive);
	if ((s.ms.state & D_PMS_MEMLIMIT_INACTIVE_FATAL) != 0)
		m.v1.inactive_attr = D_MS_MEMLIMIT_ATTR_FATAL;
	return (copyout(&m, (void *)buf, size));
}

/* memorystatus_control(command, pid, flags, buffer, buffersize) */
int
darwin_memorystatus_control(struct thread *td, void *argp)
{
	register_t *a = argp;
	uint32_t cmd = (uint32_t)a[0], flags = (uint32_t)a[2];
	pid_t pid = (int32_t)a[1];
	uint64_t buf = a[3];
	size_t size = a[4];
	struct d_ms_priority_props pp;
	struct d_ms_memlimit_props lp;
	struct ms_prio_args pa;
	struct ms_limit_args la;
	struct ms_flag_args fa;
	struct ms_snap s;
	pid_t vpid;
	int error;

	if (td->td_ucred->cr_uid != 0)		/* kauth_cred_issuser */
		return (EPERM);
	if (cmd != D_MSC_GET_PRIORITY_LIST_V2 && size > D_MS_BUFFERSIZE_MAX)
		return (EINVAL);

	switch (cmd) {
	case D_MSC_GET_PRIORITY_LIST:
		return (ms_priority_list(td, pid, buf, size,
		    sizeof(struct d_ms_entry)));
	case D_MSC_GET_PRIORITY_LIST_V2:
		return (ms_priority_list(td, pid, buf, size,
		    sizeof(struct d_ms_entry_v2)));

	case D_MSC_SET_PRIORITY_PROPERTIES:
		if (pid == 0 || buf == 0 || size != sizeof(pp) ||
		    (flags & ~D_MS_SET_PRIORITY_ASSERTION) != 0)
			return (EINVAL);
		if ((error = copyin((void *)buf, &pp, sizeof(pp))) != 0)
			return (error);
		memset(&pa, 0, sizeof(pa));
		if ((pa.priority = ms_priority_in(pp.priority)) == -3)
			return (EINVAL);
		pa.user_data = pp.user_data;
		pa.assertion = (flags & D_MS_SET_PRIORITY_ASSERTION) != 0;
		return (ms_update(td, pid, ms_set_priority_fn, &pa));

	case D_MSC_GET_PRESSURE_STATUS:
		td->td_retval[0] = 0;		/* kVMPressureNormal */
		return (0);

	case D_MSC_SET_JETSAM_HIGH_WATER_MARK:
	case D_MSC_SET_JETSAM_TASK_LIMIT:
		la.active = la.inactive = (int32_t)flags;
		la.active_fatal = la.inactive_fatal =
		    cmd == D_MSC_SET_JETSAM_TASK_LIMIT;
		return (ms_update(td, pid, ms_set_limits_fn, &la));

	case D_MSC_SET_MEMLIMIT_PROPERTIES:
		if (pid == 0 || buf == 0 || size != sizeof(lp))
			return (EINVAL);
		if ((error = copyin((void *)buf, &lp, sizeof(lp))) != 0)
			return (error);
		la.active = lp.active;
		la.inactive = lp.inactive;
		la.active_fatal = (lp.active_attr & D_MS_MEMLIMIT_ATTR_FATAL) != 0;
		la.inactive_fatal =
		    (lp.inactive_attr & D_MS_MEMLIMIT_ATTR_FATAL) != 0;
		return (ms_update(td, pid, ms_set_limits_fn, &la));

	case D_MSC_GET_MEMLIMIT_PROPERTIES:
		return (ms_get_limits(td, pid, buf, size));

	case D_MSC_PRIVILEGED_LISTENER_ENABLE:
	case D_MSC_PRIVILEGED_LISTENER_DISABLE:
		return (0);		/* no memory notifications to order */

	case D_MSC_LENIENT_MODE_ENABLE:
		if (darwin_ms_lenient)
			return (EINVAL);	/* as xnu: already on */
		darwin_ms_lenient = true;
		return (0);
	case D_MSC_LENIENT_MODE_DISABLE:
		darwin_ms_lenient = false;
		return (0);
	case D_MSC_GET_LENIENT_MODE:
		td->td_retval[0] = darwin_ms_lenient ? 1 : 0;
		return (0);

	case D_MSC_ELEVATED_INACTIVE_ENABLE:
	case D_MSC_ELEVATED_INACTIVE_DISABLE:
		if (pid == 0)
			return (EINVAL);
		fa.flag = D_PMS_USE_ELEVATED_INACTIVE;
		fa.set = cmd == D_MSC_ELEVATED_INACTIVE_ENABLE;
		return (ms_update(td, pid, ms_flag_fn, &fa));

	case D_MSC_SET_PROCESS_IS_MANAGED:
		if (pid == 0)
			return (EINVAL);
		fa.flag = D_PMS_MANAGED;
		fa.set = flags == 1;		/* == TRUE, as xnu */
		return (ms_update(td, pid, ms_flag_fn, &fa));
	case D_MSC_GET_PROCESS_IS_MANAGED:
		if (pid == 0)
			return (EINVAL);
		if ((error = ms_get(td, pid, false, &s, &vpid)) != 0)
			return (error);
		td->td_retval[0] = (s.ms.state & D_PMS_MANAGED) != 0;
		return (0);

	case D_MSC_CONVERT_MEMLIMIT_MB:
		/* pid 0 is xnu's kernproc; any other must exist */
		if (pid != 0 && (error = ms_get(td, pid, false, &s, &vpid)) != 0)
			return (error);
		td->td_retval[0] = (int32_t)flags > 0 ? (int32_t)flags :
		    INT32_MAX;			/* no default task limit */
		return (0);

	case D_MSC_REARM_MEMLIMIT:
		if ((flags & ~0xc00) != 0)	/* REARM_ACTIVE, _INACTIVE */
			return (EINVAL);
		return (ms_get(td, pid, false, &s, &vpid));

	case D_MSC_GRP_SET_PROPERTIES:
		return (ms_grp_set(td, flags, buf, size));

	default:
		return (EINVAL);
	}
}
