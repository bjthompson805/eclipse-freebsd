/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Coalitions (xnu bsd/kern/sys_coalition.c, osfmk/kern/coalition.c): the
 * groups of processes xnu accounts resources to (a resource coalition) and
 * applies jetsam to (a jetsam coalition).  Apple's launchd makes a pair
 * for each service it starts, spawns the service into them, and when the
 * service is done terminates them, waits to be told they are empty, and
 * reaps them.  Here a coalition is that bookkeeping only: nothing is
 * accounted or limited through it.
 *
 *  - Every process is in one coalition of each type.  The two default
 *    coalitions (xnu's init coalitions: IDs 1, resource, and 2, jetsam)
 *    hold every process not placed elsewhere; they are privileged, and
 *    can't be terminated or reaped.  Those launchd makes get IDs from 3.
 *  - fork puts the child in its parent's coalitions; exec keeps them;
 *    posix_spawn puts the child in those its coalition info names
 *    (darwin_coal_spawn_*() below; a resource one at least, as xnu).
 *  - coalition (458): create, terminate, reap, with xnu's rules and
 *    errors.  Only a process in a privileged coalition of the type may
 *    call it (launchd is in the defaults), and only a privileged one may
 *    spawn into another coalition.
 *  - A terminated coalition (termination requested, no process left) is
 *    reported once with a coalition_notification to the HOST_COALITION_PORT
 *    of its creator's host: its jail's, for the Apple root
 *    (mach_coalition_notify() in mach.ko).
 *  - coalition_info (459): resource usage (the tasks started and exited
 *    are counted; the rest is 0), the jetsam coalition's name, and the
 *    efficiency flag, as xnu answers them.  coalition_ledger (532) checks
 *    and keeps the logical-writes limit; nothing enforces it.
 *
 * Coalitions are per jail (my choice, as mach.ko's hosts): a process sees
 * those its jail made, and the two defaults.  When a jail starts dying its
 * launchd reaps nothing more, so its coalitions are freed then, or when
 * their last member leaves; each holds its creator's credential, which
 * would keep the jail dying until darwin.ko was unloaded.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/eventhandler.h>
#include <sys/jail.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/mutex.h>
#include <sys/osd.h>
#include <sys/proc.h>
#include <sys/queue.h>
#include <sys/ucred.h>

#include <compat/darwin/darwin.h>

static MALLOC_DEFINE(M_DARWIN_COAL, "darwin_coalition", "Darwin coalitions");

/* osfmk/mach/coalition.h */
#define	D_COALITION_TYPE_RESOURCE	0
#define	D_COALITION_TYPE_JETSAM		1
#define	D_COALITION_NUM_TYPES		2
#define	D_COALITION_CREATE_FLAGS_MASK	0xff3u
#define	D_COALITION_CREATE_FLAGS_PRIVILEGED 0x01u
#define	D_COALITION_CREATE_FLAGS_EFFICIENT 0x02u
#define	D_COALITION_TYPE_OF(f)		(((f) & 0xf0u) >> 4)
#define	D_COALITION_ROLE_OF(f)		(((f) & 0xf00u) >> 8)
#define	D_COALITION_OP_CREATE		1
#define	D_COALITION_OP_TERMINATE	2
#define	D_COALITION_OP_REAP		3
#define	D_COALITION_INFO_RESOURCE_USAGE	1
#define	D_COALITION_INFO_SET_NAME	2
#define	D_COALITION_INFO_SET_EFFICIENCY	3
#define	D_COALITION_FLAGS_EFFICIENT	0x1u
#define	D_COALITION_LEDGER_SET_LOGICAL_WRITES_LIMIT 1
#define	D_COALITION_MAX_LOGICAL_WRITES_LIMIT ((int64_t)1 << 24)
#define	D_THREAD_GROUP_MAXNAME		32
#define	D_COALITION_RESOURCE_USAGE_SIZE	(60 * sizeof(uint64_t))

struct darwin_coal {
	LIST_ENTRY(darwin_coal) link;
	uint64_t	id;
	int		type;
	int		role;
	bool		privileged;
	bool		efficient;
	bool		termrequested;
	bool		terminated;	/* requested and empty: notified */
	bool		orphaned;	/* its jail is dying: freed when empty */
	int		active;		/* members, and spawns about to join */
	uint64_t	started;	/* processes that joined */
	uint64_t	exited;		/* and left */
	int64_t		writes_limit;	/* coalition_ledger; -1: none */
	struct ucred	*cred;		/* the creator's; NULL: a default */
	char		name[D_THREAD_GROUP_MAXNAME];
};

/* A process placed in coalitions other than the defaults. */
struct darwin_coal_member {
	LIST_ENTRY(darwin_coal_member) link;
	struct proc	*p;
	struct darwin_coal *c[D_COALITION_NUM_TYPES];
};

static struct mtx darwin_coal_mtx;
MTX_SYSINIT(darwin_coal, &darwin_coal_mtx, "darwin coalitions", MTX_DEF);
static LIST_HEAD(, darwin_coal) darwin_coals =
    LIST_HEAD_INITIALIZER(darwin_coals);
static struct darwin_coal darwin_coal_default[D_COALITION_NUM_TYPES];
static uint64_t darwin_coal_next_id = 3;

#define	DARWIN_COAL_MHASH	64
static LIST_HEAD(, darwin_coal_member) darwin_coal_members[DARWIN_COAL_MHASH];
#define	MHASH(p)	(&darwin_coal_members[(p)->p_pid % DARWIN_COAL_MHASH])
static u_int darwin_coal_nmembers;	/* fork and exit skip the lock at 0 */
static eventhandler_tag darwin_coal_fork_tag, darwin_coal_exit_tag;
static int darwin_coal_jail_slot;	/* for PR_METHOD_REMOVE */

static void
darwin_coal_free(struct darwin_coal *c)
{

	mtx_assert(&darwin_coal_mtx, MA_OWNED);
	LIST_REMOVE(c, link);
	crfree(c->cred);
	free(c, M_DARWIN_COAL);
}

static struct darwin_coal_member *
darwin_coal_member_find(struct proc *p)
{
	struct darwin_coal_member *m;

	mtx_assert(&darwin_coal_mtx, MA_OWNED);
	LIST_FOREACH(m, MHASH(p), link)
		if (m->p == p)
			return (m);
	return (NULL);
}

/* p's coalition of type, a default one when p was placed in none. */
static struct darwin_coal *
darwin_coal_of(struct proc *p, int type)
{
	struct darwin_coal_member *m;

	mtx_assert(&darwin_coal_mtx, MA_OWNED);
	if ((m = darwin_coal_member_find(p)) != NULL && m->c[type] != NULL)
		return (m->c[type]);
	return (&darwin_coal_default[type]);
}

/*
 * p's coalition ids, by type (proc_info's PROC_PIDCOALITIONINFO: xnu
 * proc_coalitionids()).  p is held.
 */
void
darwin_coal_ids(struct proc *p, uint64_t ids[D_COALITION_NUM_TYPES])
{
	int i;

	mtx_lock(&darwin_coal_mtx);
	for (i = 0; i < D_COALITION_NUM_TYPES; i++)
		ids[i] = darwin_coal_of(p, i)->id;
	mtx_unlock(&darwin_coal_mtx);
}

/* The coalition id as td's jail sees it: its own, or a default. */
static struct darwin_coal *
darwin_coal_find(struct thread *td, uint64_t id)
{
	struct darwin_coal *c;
	int i;

	mtx_assert(&darwin_coal_mtx, MA_OWNED);
	for (i = 0; i < D_COALITION_NUM_TYPES; i++)
		if (darwin_coal_default[i].id == id)
			return (&darwin_coal_default[i]);
	LIST_FOREACH(c, &darwin_coals, link)
		if (c->id == id &&
		    c->cred->cr_prison == td->td_ucred->cr_prison)
			return (c);
	return (NULL);
}

/* A coalition notification to send once the lock is dropped. */
struct darwin_coal_note {
	uint64_t	id;
	struct ucred	*cred;
};

/*
 * c loses one active process.  Emptied with its termination requested, it
 * is terminated, and *note says whom to tell (xnu
 * coalition_remove_active()).  Emptied with its jail dying, it is freed;
 * the caller doesn't use it again.
 */
static void
darwin_coal_deactivate(struct darwin_coal *c, struct darwin_coal_note *note)
{

	mtx_assert(&darwin_coal_mtx, MA_OWNED);
	KASSERT(c->active > 0, ("darwin coalition %ju: active %d",
	    (uintmax_t)c->id, c->active));
	if (--c->active == 0 && c->orphaned) {
		darwin_coal_free(c);
		return;
	}
	if (c->active == 0 && c->termrequested && !c->terminated) {
		c->terminated = true;
		note->id = c->id;
		note->cred = crhold(c->cred);
	}
}

static void
darwin_coal_notify(struct darwin_coal_note *note)
{

	if (note->cred == NULL)
		return;
	/* A jail being removed has no host left to tell. */
	if (prison_isalive(note->cred->cr_prison))
		mach_coalition_notify(note->cred, note->id, 0);
	crfree(note->cred);
	note->cred = NULL;
}

/* fork: the child joins its parent's coalitions (xnu task_create). */
static void
darwin_coal_fork(void *arg __unused, struct proc *p1, struct proc *p2,
    int flags __unused)
{
	struct darwin_coal_member *m, *nm;
	int i;

	if (atomic_load_int(&darwin_coal_nmembers) == 0)
		return;
	mtx_lock(&darwin_coal_mtx);
	m = darwin_coal_member_find(p1);
	mtx_unlock(&darwin_coal_mtx);
	if (m == NULL)
		return;
	nm = malloc(sizeof(*nm), M_DARWIN_COAL, M_WAITOK | M_ZERO);
	nm->p = p2;
	mtx_lock(&darwin_coal_mtx);
	if ((m = darwin_coal_member_find(p1)) == NULL) {
		mtx_unlock(&darwin_coal_mtx);
		free(nm, M_DARWIN_COAL);
		return;
	}
	for (i = 0; i < D_COALITION_NUM_TYPES; i++)
		if ((nm->c[i] = m->c[i]) != NULL) {
			nm->c[i]->active++;
			nm->c[i]->started++;
		}
	LIST_INSERT_HEAD(MHASH(p2), nm, link);
	darwin_coal_nmembers++;
	mtx_unlock(&darwin_coal_mtx);
}

/* exit: the process leaves its coalitions. */
static void
darwin_coal_exit(void *arg __unused, struct proc *p)
{
	struct darwin_coal_note note[D_COALITION_NUM_TYPES] = {};
	struct darwin_coal_member *m;
	int i;

	if (atomic_load_int(&darwin_coal_nmembers) == 0)
		return;
	mtx_lock(&darwin_coal_mtx);
	if ((m = darwin_coal_member_find(p)) != NULL) {
		LIST_REMOVE(m, link);
		darwin_coal_nmembers--;
		for (i = 0; i < D_COALITION_NUM_TYPES; i++)
			if (m->c[i] != NULL) {
				m->c[i]->exited++;
				darwin_coal_deactivate(m->c[i], &note[i]);
			}
	}
	mtx_unlock(&darwin_coal_mtx);
	free(m, M_DARWIN_COAL);
	for (i = 0; i < D_COALITION_NUM_TYPES; i++)
		darwin_coal_notify(&note[i]);
}

/*
 * posix_spawn, before the fork: the coalitions the spawn's coalition info
 * (struct _posix_spawn_coalition_info: per type an id, a role and padding,
 * 24 bytes) names, each held active until darwin_coal_spawn_adopt() or
 * _release() (xnu posix_spawn: coalition_find_and_activate_by_id()).
 */
int
darwin_coal_spawn_get(struct thread *td, uint64_t uaddr, uint64_t size,
    struct darwin_coal_spawn *cs)
{
	struct {
		uint64_t	id;
		uint32_t	role;
		uint32_t	reserved1;
		uint64_t	reserved2;
	} info[D_COALITION_NUM_TYPES];
	struct darwin_coal *c;
	int error, i;

	memset(cs, 0, sizeof(*cs));
	if (uaddr == 0)
		return (0);
	memset(info, 0, sizeof(info));
	if ((error = copyin((void *)uaddr, info, MIN(size, sizeof(info)))) !=
	    0)
		return (error);
	mtx_lock(&darwin_coal_mtx);
	for (i = 0; i < D_COALITION_NUM_TYPES && error == 0; i++) {
		if (info[i].id == 0)
			continue;
		if (!darwin_coal_of(td->td_proc, i)->privileged)
			error = EPERM;
		else if ((c = darwin_coal_find(td, info[i].id)) == NULL ||
		    c->terminated || c->type != i)
			error = ESRCH;
		else {
			c->active++;
			cs->c[i] = c;
		}
	}
	/* Coalition info without a resource coalition: EINVAL, as xnu. */
	if (error == 0 && cs->c[D_COALITION_TYPE_RESOURCE] == NULL)
		error = EINVAL;
	mtx_unlock(&darwin_coal_mtx);
	if (error != 0)
		darwin_coal_spawn_release(cs);
	return (error);
}

/* The spawned child p2 (forked, not yet run) joins the held coalitions. */
void
darwin_coal_spawn_adopt(struct proc *p2, struct darwin_coal_spawn *cs)
{
	struct darwin_coal_note note[D_COALITION_NUM_TYPES] = {};
	struct darwin_coal_member *m, *nm;
	int i;

	if (cs->c[D_COALITION_TYPE_RESOURCE] == NULL &&
	    cs->c[D_COALITION_TYPE_JETSAM] == NULL)
		return;
	nm = malloc(sizeof(*nm), M_DARWIN_COAL, M_WAITOK | M_ZERO);
	mtx_lock(&darwin_coal_mtx);
	if ((m = darwin_coal_member_find(p2)) == NULL) {
		m = nm;
		nm = NULL;
		m->p = p2;
		LIST_INSERT_HEAD(MHASH(p2), m, link);
		darwin_coal_nmembers++;
	}
	for (i = 0; i < D_COALITION_NUM_TYPES; i++) {
		if (cs->c[i] == NULL)
			continue;
		if (m->c[i] != NULL)		/* inherited at fork */
			darwin_coal_deactivate(m->c[i], &note[i]);
		m->c[i] = cs->c[i];		/* the activation moves to it */
		m->c[i]->started++;
		cs->c[i] = NULL;
	}
	mtx_unlock(&darwin_coal_mtx);
	free(nm, M_DARWIN_COAL);
	for (i = 0; i < D_COALITION_NUM_TYPES; i++)
		darwin_coal_notify(&note[i]);
}

/* Drop what darwin_coal_spawn_get() held and _adopt() didn't take. */
void
darwin_coal_spawn_release(struct darwin_coal_spawn *cs)
{
	struct darwin_coal_note note[D_COALITION_NUM_TYPES] = {};
	int i;

	mtx_lock(&darwin_coal_mtx);
	for (i = 0; i < D_COALITION_NUM_TYPES; i++)
		if (cs->c[i] != NULL) {
			darwin_coal_deactivate(cs->c[i], &note[i]);
			cs->c[i] = NULL;
		}
	mtx_unlock(&darwin_coal_mtx);
	for (i = 0; i < D_COALITION_NUM_TYPES; i++)
		darwin_coal_notify(&note[i]);
}

static int
darwin_coal_create(struct thread *td, uint64_t *cidp, uint32_t flags)
{
	struct darwin_coal *c;
	uint64_t id;
	int error, type = D_COALITION_TYPE_OF(flags);

	if ((flags & ~D_COALITION_CREATE_FLAGS_MASK) != 0 ||
	    type >= D_COALITION_NUM_TYPES)
		return (EINVAL);
	c = malloc(sizeof(*c), M_DARWIN_COAL, M_WAITOK | M_ZERO);
	c->type = type;
	c->role = D_COALITION_ROLE_OF(flags);
	c->privileged = (flags & D_COALITION_CREATE_FLAGS_PRIVILEGED) != 0;
	c->efficient = (flags & D_COALITION_CREATE_FLAGS_EFFICIENT) != 0;
	c->writes_limit = -1;
	c->cred = crhold(td->td_ucred);
	mtx_lock(&darwin_coal_mtx);
	id = c->id = darwin_coal_next_id++;
	LIST_INSERT_HEAD(&darwin_coals, c, link);
	mtx_unlock(&darwin_coal_mtx);
	if ((error = copyout(&id, cidp, sizeof(id))) != 0) {
		/* xnu leaves it to leak; nobody has its id, so it goes */
		mtx_lock(&darwin_coal_mtx);
		LIST_REMOVE(c, link);
		mtx_unlock(&darwin_coal_mtx);
		crfree(c->cred);
		free(c, M_DARWIN_COAL);
	}
	return (error);
}

static int
darwin_coal_terminate(struct thread *td, uint64_t *cidp, uint32_t flags)
{
	struct darwin_coal_note note = {};
	struct darwin_coal *c;
	uint64_t id;
	int error;

	if (flags != 0)
		return (EINVAL);
	if ((error = copyin(cidp, &id, sizeof(id))) != 0)
		return (error);
	mtx_lock(&darwin_coal_mtx);
	if ((c = darwin_coal_find(td, id)) == NULL)
		error = ESRCH;
	else if (c->cred == NULL)
		error = EPERM;			/* a default */
	else if (c->termrequested)
		error = EALREADY;
	else {
		c->termrequested = true;
		if (c->active == 0) {
			c->terminated = true;
			note.id = c->id;
			note.cred = crhold(c->cred);
		}
	}
	mtx_unlock(&darwin_coal_mtx);
	darwin_coal_notify(&note);
	return (error);
}

static int
darwin_coal_reap(struct thread *td, uint64_t *cidp, uint32_t flags)
{
	struct darwin_coal *c;
	uint64_t id;
	int error;

	if (flags != 0)
		return (EINVAL);
	if ((error = copyin(cidp, &id, sizeof(id))) != 0)
		return (error);
	mtx_lock(&darwin_coal_mtx);
	if ((c = darwin_coal_find(td, id)) == NULL)
		error = ESRCH;
	else if (c->cred == NULL)
		error = EPERM;
	else if (!c->terminated || c->active > 0)
		error = EBUSY;
	else
		LIST_REMOVE(c, link);
	mtx_unlock(&darwin_coal_mtx);
	if (error == 0) {
		crfree(c->cred);
		free(c, M_DARWIN_COAL);
	}
	return (error);
}

/* coalition(operation, cid, flags) (458) */
int
darwin_coalition(struct thread *td, void *argp)
{
	register_t *a = argp;
	uint32_t op = (uint32_t)a[0], flags = (uint32_t)a[2];
	uint64_t *cidp = (uint64_t *)a[1];
	int type = D_COALITION_TYPE_OF(flags);
	bool privileged;

	mtx_lock(&darwin_coal_mtx);
	privileged = type < D_COALITION_NUM_TYPES &&
	    darwin_coal_of(td->td_proc, type)->privileged;
	mtx_unlock(&darwin_coal_mtx);
	if (!privileged)
		return (type < D_COALITION_NUM_TYPES ? EPERM : EINVAL);
	switch (op) {
	case D_COALITION_OP_CREATE:
		return (darwin_coal_create(td, cidp, flags));
	case D_COALITION_OP_TERMINATE:
		return (darwin_coal_terminate(td, cidp, flags));
	case D_COALITION_OP_REAP:
		return (darwin_coal_reap(td, cidp, flags));
	default:
		return (ENOSYS);
	}
}

/* coalition_info(flavor, cid, buffer, bufsize) (459) */
int
darwin_coalition_info(struct thread *td, void *argp)
{
	register_t *a = argp;
	uint32_t flavor = (uint32_t)a[0];
	void *buf = (void *)a[2];
	uint64_t id, bufsize, *cru, eflags = 0;
	char name[D_THREAD_GROUP_MAXNAME];
	struct darwin_coal *c;
	int error, type;

	if ((error = copyin((void *)a[1], &id, sizeof(id))) != 0)
		return (error);
	if ((error = copyin((void *)a[3], &bufsize, sizeof(bufsize))) != 0)
		return (error);
	cru = malloc(D_COALITION_RESOURCE_USAGE_SIZE, M_DARWIN_COAL,
	    M_WAITOK | M_ZERO);
	memset(name, 0, sizeof(name));
	if (flavor == D_COALITION_INFO_SET_NAME)
		error = copyin(buf, name, MIN(bufsize, sizeof(name) - 1));
	else if (flavor == D_COALITION_INFO_SET_EFFICIENCY)
		error = copyin(buf, &eflags, MIN(bufsize, sizeof(eflags)));
	if (error != 0)
		goto out;
	mtx_lock(&darwin_coal_mtx);
	if ((c = darwin_coal_find(td, id)) == NULL) {
		mtx_unlock(&darwin_coal_mtx);
		error = ESRCH;
		goto out;
	}
	type = c->type;
	if (flavor == D_COALITION_INFO_RESOURCE_USAGE) {
		cru[0] = c->started;		/* tasks_started */
		cru[1] = c->exited;		/* tasks_exited */
	} else if (flavor == D_COALITION_INFO_SET_NAME &&
	    type == D_COALITION_TYPE_JETSAM)
		strlcpy(c->name, name, sizeof(c->name));
	mtx_unlock(&darwin_coal_mtx);

	switch (flavor) {
	case D_COALITION_INFO_RESOURCE_USAGE:
		error = copyout(cru, buf,
		    MIN(bufsize, D_COALITION_RESOURCE_USAGE_SIZE));
		break;
	case D_COALITION_INFO_SET_NAME:
		error = type == D_COALITION_TYPE_JETSAM ? 0 : EINVAL;
		break;
	case D_COALITION_INFO_SET_EFFICIENCY:
		if (type != D_COALITION_TYPE_JETSAM ||
		    (eflags & D_COALITION_FLAGS_EFFICIENT) == 0)
			error = EINVAL;
		else
			error = ENOTSUP;	/* only at create, now */
		break;
	default:
		error = EINVAL;
		break;
	}
out:
	free(cru, M_DARWIN_COAL);
	return (error);
}

/* coalition_ledger(operation, cid, buffer, bufsize) (532) */
int
darwin_coalition_ledger(struct thread *td, void *argp)
{
	register_t *a = argp;
	uint64_t id, bufsize;
	int64_t limit = 0;
	struct darwin_coal *c;
	int error;

	if (td->td_ucred->cr_uid != 0)
		return (EPERM);
	if ((error = copyin((void *)a[1], &id, sizeof(id))) != 0 ||
	    (error = copyin((void *)a[3], &bufsize, sizeof(bufsize))) != 0)
		return (error);
	if ((uint32_t)a[0] == D_COALITION_LEDGER_SET_LOGICAL_WRITES_LIMIT &&
	    (error = copyin((void *)a[2], &limit, MIN(bufsize,
	    sizeof(limit)))) != 0)
		return (error);
	mtx_lock(&darwin_coal_mtx);
	if ((c = darwin_coal_find(td, id)) == NULL)
		error = ESRCH;
	else if ((uint32_t)a[0] !=
	    D_COALITION_LEDGER_SET_LOGICAL_WRITES_LIMIT ||
	    c->type != D_COALITION_TYPE_RESOURCE)
		error = EINVAL;
	else if (limit > D_COALITION_MAX_LOGICAL_WRITES_LIMIT || limit == 0 ||
	    limit < -1)
		error = EINVAL;
	else
		c->writes_limit = limit;
	mtx_unlock(&darwin_coal_mtx);
	return (error);
}

/*
 * A jail starts dying (removed, or its last process gone): its coalitions
 * without members go now, the others when they empty.
 */
static int
darwin_coal_jail_remove(void *obj, void *data __unused)
{
	struct prison *pr = obj;
	struct darwin_coal *c, *tc;

	mtx_lock(&darwin_coal_mtx);
	LIST_FOREACH_SAFE(c, &darwin_coals, link, tc) {
		if (c->cred->cr_prison != pr)
			continue;
		if (c->active == 0)
			darwin_coal_free(c);
		else
			c->orphaned = true;
	}
	mtx_unlock(&darwin_coal_mtx);
	return (0);
}

void
darwin_coalition_init(void)
{
	osd_method_t methods[PR_MAXMETHOD] = {
		[PR_METHOD_REMOVE] = darwin_coal_jail_remove,
	};
	int i;

	for (i = 0; i < DARWIN_COAL_MHASH; i++)
		LIST_INIT(&darwin_coal_members[i]);
	for (i = 0; i < D_COALITION_NUM_TYPES; i++) {
		darwin_coal_default[i].id = i + 1;
		darwin_coal_default[i].type = i;
		darwin_coal_default[i].role = 1;	/* ROLE_SYSTEM */
		darwin_coal_default[i].privileged = true;
		darwin_coal_default[i].writes_limit = -1;
	}
	darwin_coal_fork_tag = EVENTHANDLER_REGISTER(process_fork,
	    darwin_coal_fork, NULL, EVENTHANDLER_PRI_ANY);
	darwin_coal_exit_tag = EVENTHANDLER_REGISTER(process_exit,
	    darwin_coal_exit, NULL, EVENTHANDLER_PRI_ANY);
	darwin_coal_jail_slot = osd_jail_register(NULL, methods);
}

void
darwin_coalition_fini(void)
{
	struct darwin_coal_member *m;
	struct darwin_coal *c;
	int i;

	osd_jail_deregister(darwin_coal_jail_slot);
	EVENTHANDLER_DEREGISTER(process_fork, darwin_coal_fork_tag);
	EVENTHANDLER_DEREGISTER(process_exit, darwin_coal_exit_tag);
	for (i = 0; i < DARWIN_COAL_MHASH; i++)
		while ((m = LIST_FIRST(&darwin_coal_members[i])) != NULL) {
			LIST_REMOVE(m, link);
			free(m, M_DARWIN_COAL);
		}
	darwin_coal_nmembers = 0;
	while ((c = LIST_FIRST(&darwin_coals)) != NULL) {
		LIST_REMOVE(c, link);
		crfree(c->cred);
		free(c, M_DARWIN_COAL);
	}
}
