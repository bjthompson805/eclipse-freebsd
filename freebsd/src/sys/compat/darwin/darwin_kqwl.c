/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Darwin's kevent workqueue and workloops (xnu bsd/kern/kern_event.c), as
 * Apple's libdispatch uses them:
 *
 *  - the workqueue kqueue (kevent_qos with KEVENT_FLAG_WORKQ): its events
 *    are handed to a workqueue thread that comes out as the event manager
 *    (WQ_FLAG_THREAD_KEVENT | WQ_FLAG_THREAD_EVENT_MANAGER), one at a time;
 *  - workloops (kevent_id (375), KEVENT_FLAG_WORKLOOP): a kqueue per id,
 *    made on first use, with the EVFILT_WORKLOOP knotes kept here: the
 *    thread request (NOTE_WL_THREAD_REQUEST) that asks for a servicer, the
 *    synchronous waiters (NOTE_WL_SYNC_WAIT, NOTE_WL_SYNC_WAKE), ownership
 *    (NOTE_WL_DISCOVER_OWNER, NOTE_WL_END_OWNERSHIP: no servicer while a
 *    thread owns the workloop) and the debounce (EV_EXTIDX_WL_ADDR, MASK
 *    and VALUE, ESTALE).  A workloop's thread request and its kqueue's
 *    events go to one bound thread at a time (WQ_FLAG_THREAD_WORKLOOP),
 *    with the workloop's id right below the event list.
 *
 * Both are FreeBSD kqueues darwin.ko holds without a descriptor.  A
 * kernel filter, EVFILT_DARWINKQ (sys/event.h), watches each from a
 * per-process monitor kqueue: kqueue_task() calls its f_event when events
 * are queued on the watched kqueue, and that asks the workqueue
 * (darwin_workq.c) for a servicer.  A workloop goes away once it has no
 * knotes, no servicer, no owner and no call in progress.
 *
 * Not done: QoS beyond picking the servicer's class (no overrides or
 * turnstiles), NOTE_WL_SYNC_IPC beyond keeping the knote, the workqueue
 * kqueue's QoS buckets (all its events go to the event manager), and
 * KEVENT_FLAG_STACK_DATA's top-down fill (the data area is filled bottom
 * up, below the workloop id).
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/callout.h>
#include <sys/capsicum.h>
#include <sys/event.h>
#include <sys/fcntl.h>
#include <sys/file.h>
#include <sys/filedesc.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/mutex.h>
#include <sys/selinfo.h>
#include <sys/eventvar.h>
#include <sys/proc.h>
#include <sys/queue.h>
#include <sys/sx.h>
#include <sys/syscallsubr.h>
#include <sys/time.h>

#include <compat/darwin/darwin.h>
#include <compat/darwin/darwin_workq.h>

/* bsd/sys/event.h, event_private.h */
#define	D_EVFILT_WORKLOOP	(-17)
#define	D_EV_ADD		0x0001
#define	D_EV_DELETE		0x0002
#define	D_EV_ENABLE		0x0004
#define	D_EV_DISABLE		0x0008
#define	D_EV_CLEAR		0x0020
#define	D_EV_RECEIPT		0x0040
#define	D_EV_ERROR		0x4000
#define	KEVENT_FLAG_IMMEDIATE	0x000001
#define	KEVENT_FLAG_ERROR_EVENTS 0x000002
#define	KEVENT_FLAG_STACK_DATA	0x000008
#define	KEVENT_FLAG_WORKLOOP	0x000400
#define	KEVENT_FLAG_DYNAMIC_KQ_MUST_EXIST	0x020000
#define	KEVENT_FLAG_DYNAMIC_KQ_MUST_NOT_EXIST	0x040000
#define	KEVENT_ID_FLAGS		(KEVENT_FLAG_IMMEDIATE |		\
	KEVENT_FLAG_ERROR_EVENTS | KEVENT_FLAG_STACK_DATA |		\
	KEVENT_FLAG_WORKLOOP | KEVENT_FLAG_DYNAMIC_KQ_MUST_EXIST |	\
	KEVENT_FLAG_DYNAMIC_KQ_MUST_NOT_EXIST)
#define	NOTE_WL_THREAD_REQUEST	0x00000001
#define	NOTE_WL_SYNC_WAIT	0x00000004
#define	NOTE_WL_SYNC_WAKE	0x00000008
#define	NOTE_WL_SYNC_IPC	0x80000000
#define	NOTE_WL_COMMANDS_MASK	0x8000000f
#define	NOTE_WL_UPDATE_QOS	0x00000010
#define	NOTE_WL_END_OWNERSHIP	0x00000020
#define	NOTE_WL_DISCOVER_OWNER	0x00000080
#define	NOTE_WL_IGNORE_ESTALE	0x00000100
#define	NOTE_WL_UPDATES_MASK	0x000001f0
#define	EV_EXTIDX_WL_ADDR	1
#define	EV_EXTIDX_WL_MASK	2
#define	EV_EXTIDX_WL_VALUE	3

#define	KQWL_MAX_CHANGES	64	/* per kevent_id call (my limit) */
#define	KQWL_HASH_SIZE		64

#define	KEV_SIZE	sizeof(struct darwin_kevent_qos)

bool darwin_kqwl_ready;

/* ---- EVFILT_DARWINKQ: a kqueue's events wake its servicer ---- */

static int
filt_dkq_attach(struct knote *kn)
{
	struct darwin_wq *wq = darwin_proc_get_wq(curproc);
	struct darwin_kqwl *kqwl;

	/* only darwin.ko's own, from kqwl_monitor() on the monitor kqueue */
	if (wq == NULL || wq->mon_fp == NULL ||
	    kn->kn_kq != wq->mon_fp->f_data ||
	    (kqwl = wq->attaching) == NULL ||
	    kn->kn_id != (uintptr_t)kqwl)
		return (EINVAL);
	kn->kn_hook = kqwl;
	knlist_add(&kqwl->kq->kq_sel.si_note, kn, 0);
	return (0);
}

static void
filt_dkq_detach(struct knote *kn)
{
	struct darwin_kqwl *kqwl = kn->kn_hook;

	knlist_remove(&kqwl->kq->kq_sel.si_note, kn, 0);
}

/* The watched kqueue's lock is held (kqueue_task, or the attach). */
static int
filt_dkq_event(struct knote *kn, long hint __unused)
{
	struct darwin_kqwl *kqwl = kn->kn_hook;
	struct darwin_wq *wq = kqwl->wq;

	if (kqwl->kq->kq_count > 0) {
		/* no thread can be made here: wq_dispatch keeps an idle one */
		mtx_lock(&wq->mtx);
		(void)wq_kqwl_redrive(wq, kqwl);
		mtx_unlock(&wq->mtx);
	}
	return (0);			/* never active itself */
}

static const struct filterops dkq_filtops = {
	.f_isfd = 0,
	.f_attach = filt_dkq_attach,
	.f_detach = filt_dkq_detach,
	.f_event = filt_dkq_event,
};

void
darwin_kqwl_init(void)
{
	int error;

	error = kqueue_add_filteropts(EVFILT_DARWINKQ, &dkq_filtops);
	darwin_kqwl_ready = error == 0;
	if (error != 0)
		printf("darwin: no kevent workqueue or workloops: "
		    "EVFILT_DARWINKQ (%d) not registered (%d); "
		    "the kernel needs its filter slot\n", EVFILT_DARWINKQ, error);
}

int
darwin_kqwl_fini(void)
{
	int error;

	if (!darwin_kqwl_ready)
		return (0);
	error = kqueue_del_filteropts(EVFILT_DARWINKQ);
	if (error == 0)
		darwin_kqwl_ready = false;
	return (error);
}

/* ---- the kqueues ---- */

/* A kqueue darwin.ko holds: made as a descriptor, which is then closed. */
static int
kqwl_kqueue(struct thread *td, struct file **fpp)
{
	register_t oretval = td->td_retval[0];
	int error, fd;

	error = kern_kqueue(td, O_CLOEXEC, false, NULL);
	if (error != 0)
		return (error);
	fd = (int)td->td_retval[0];
	td->td_retval[0] = oretval;
	if ((error = fget(td, fd, &cap_no_rights, fpp)) != 0)
		return (error);
	if ((*fpp)->f_type != DTYPE_KQUEUE) {	/* replaced meanwhile */
		fdrop(*fpp, td);
		return (EAGAIN);
	}
	fdclose(td, *fpp, fd);
	return (0);
}

static int
kqwl_kev_copyin(void *arg, struct kevent *kevp, int count)
{
	struct kevent **kevpp = arg;

	memcpy(kevp, *kevpp, count * sizeof(*kevp));
	*kevpp += count;
	return (0);
}

static int
kqwl_kev_copyout(void *arg __unused, struct kevent *kevp __unused,
    int count __unused)
{

	return (0);
}

/* Start (add) or stop watching kqwl's kqueue (wq->kq_sx held). */
static int
kqwl_monitor(struct thread *td, struct darwin_kqwl *kqwl, bool add)
{
	struct darwin_wq *wq = kqwl->wq;
	struct kevent kev, *kevp = &kev;
	struct kevent_copyops ops = {
		.arg = &kevp,
		.k_copyout = kqwl_kev_copyout,
		.k_copyin = kqwl_kev_copyin,
		.kevent_size = sizeof(struct kevent),
	};
	struct timespec zero = { 0, 0 };
	register_t oretval = td->td_retval[0];
	int error;

	sx_assert(&wq->kq_sx, SA_XLOCKED);
	EV_SET(&kev, (uintptr_t)kqwl, EVFILT_DARWINKQ, add ? EV_ADD : EV_DELETE,
	    0, 0, kqwl);
	wq->attaching = add ? kqwl : NULL;
	error = kern_kevent_fp(td, wq->mon_fp, 1, 0, &ops, &zero);
	wq->attaching = NULL;
	td->td_retval[0] = oretval;
	return (error);
}

/* A new kqwl for id (0: the workqueue kqueue), one reference (kq_sx held). */
static int
kqwl_create(struct thread *td, struct darwin_wq *wq, uint64_t id,
    struct darwin_kqwl **kqwlp)
{
	struct darwin_kqwl *kqwl;
	int error;

	sx_assert(&wq->kq_sx, SA_XLOCKED);
	if (wq->mon_fp == NULL && (error = kqwl_kqueue(td, &wq->mon_fp)) != 0)
		return (error);
	kqwl = malloc(sizeof(*kqwl), M_DARWIN_WQ, M_WAITOK | M_ZERO);
	if ((error = kqwl_kqueue(td, &kqwl->fp)) != 0) {
		free(kqwl, M_DARWIN_WQ);
		return (error);
	}
	kqwl->kq = kqwl->fp->f_data;
	kqwl->wq = wq;
	kqwl->id = id;
	kqwl->refs = 1;
	sx_init(&kqwl->sx, "darwin workloop");
	LIST_INIT(&kqwl->knotes);
	if ((error = kqwl_monitor(td, kqwl, true)) != 0) {
		fdrop(kqwl->fp, td);
		sx_destroy(&kqwl->sx);
		free(kqwl, M_DARWIN_WQ);
		return (error);
	}
	*kqwlp = kqwl;
	return (0);
}

/* Unwatched, unhashed and unused: free kqwl. */
static void
kqwl_destroy(struct thread *td, struct darwin_kqwl *kqwl)
{
	struct darwin_wq *wq = kqwl->wq;
	struct darwin_wlknote *kn;
	int error;

	sx_xlock(&wq->kq_sx);
	error = kqwl_monitor(td, kqwl, false);
	sx_xunlock(&wq->kq_sx);
	if (error != 0) {
		/* still on its kqueue's note list: closing it would panic */
		darwin_log("darwin: pid %d: workloop %#jx kept, its monitor "
		    "knote stays (%d)\n", wq->p->p_pid, (uintmax_t)kqwl->id,
		    error);
		return;
	}
	fdrop(kqwl->fp, td);
	free(kqwl->treq, M_DARWIN_WQ);
	while ((kn = LIST_FIRST(&kqwl->knotes)) != NULL) {
		LIST_REMOVE(kn, link);
		free(kn, M_DARWIN_WQ);
	}
	sx_destroy(&kqwl->sx);
	free(kqwl, M_DARWIN_WQ);
}

static bool
kqwl_idle(struct darwin_kqwl *kqwl)
{

	return (kqwl->servicer == NULL && !kqwl->req.queued &&
	    kqwl->treq == NULL && LIST_EMPTY(&kqwl->knotes) &&
	    kqwl->owner == 0);
}

/* Whether any knote is registered on kq. */
static bool
kq_has_knotes(struct kqueue *kq)
{
	bool any = false;
	u_long i;

	mtx_lock(&kq->kq_lock);
	for (i = 0; !any && i < (u_long)kq->kq_knlistsize; i++)
		any = !SLIST_EMPTY(&kq->kq_knlist[i]);
	for (i = 0; !any && kq->kq_knhashmask != 0 &&
	    i <= kq->kq_knhashmask; i++)
		any = !SLIST_EMPTY(&kq->kq_knhash[i]);
	mtx_unlock(&kq->kq_lock);
	return (any);
}

/*
 * Drop a reference; a workloop left with nothing goes away.  Its kqueue
 * is looked at unlocked, so a lookup meanwhile (gen) keeps it.
 */
void
kqwl_rele(struct thread *td, struct darwin_kqwl *kqwl)
{
	struct darwin_wq *wq = kqwl->wq;
	bool empty;
	u_int gen;

	mtx_lock(&wq->mtx);
	if (kqwl->refs > 1 || kqwl->id == 0 || !kqwl_idle(kqwl)) {
		kqwl->refs--;
		mtx_unlock(&wq->mtx);
		return;
	}
	gen = kqwl->gen;
	mtx_unlock(&wq->mtx);
	empty = !kq_has_knotes(kqwl->kq);
	mtx_lock(&wq->mtx);
	if (--kqwl->refs != 0 || !empty || gen != kqwl->gen ||
	    !kqwl_idle(kqwl) || kqwl->dead) {
		mtx_unlock(&wq->mtx);
		return;
	}
	LIST_REMOVE(kqwl, hash);
	kqwl->dead = true;
	mtx_unlock(&wq->mtx);
	kqwl_destroy(td, kqwl);
}

static struct darwin_kqwl *
kqwl_find(struct darwin_wq *wq, uint64_t id)
{
	struct darwin_kqwl *kqwl;

	mtx_assert(&wq->mtx, MA_OWNED);
	if (wq->wlhash == NULL)
		return (NULL);
	LIST_FOREACH(kqwl, &wq->wlhash[(id >> 4 ^ id >> 16) & wq->wlhashmask],
	    hash)
		if (kqwl->id == id) {
			kqwl->refs++;
			kqwl->gen++;
			return (kqwl);
		}
	return (NULL);
}

/*
 * Workloop id, with a reference: made if not there, unless flags has
 * KEVENT_FLAG_DYNAMIC_KQ_MUST_EXIST (ENOENT); with _MUST_NOT_EXIST, EEXIST
 * if there.
 */
static int
kqwl_lookup(struct thread *td, struct darwin_wq *wq, uint64_t id,
    u_int flags, struct darwin_kqwl **kqwlp)
{
	struct darwin_kqwl_head *hash;
	struct darwin_kqwl *kqwl;
	u_long mask;
	int error = 0;

	mtx_lock(&wq->mtx);
	kqwl = kqwl_find(wq, id);
	mtx_unlock(&wq->mtx);
	if (kqwl == NULL && (flags & KEVENT_FLAG_DYNAMIC_KQ_MUST_EXIST) != 0)
		return (ENOENT);
	if (kqwl == NULL) {
		sx_xlock(&wq->kq_sx);
		mtx_lock(&wq->mtx);
		kqwl = kqwl_find(wq, id);
		mtx_unlock(&wq->mtx);
		if (kqwl == NULL) {
			if (wq->wlhash == NULL) {
				hash = hashinit(KQWL_HASH_SIZE, M_DARWIN_WQ,
				    &mask);
				mtx_lock(&wq->mtx);
				wq->wlhash = hash;
				wq->wlhashmask = mask;
				mtx_unlock(&wq->mtx);
			}
			error = kqwl_create(td, wq, id, &kqwl);
			if (error == 0) {
				mtx_lock(&wq->mtx);
				LIST_INSERT_HEAD(&wq->wlhash[(id >> 4 ^ id >> 16) &
				    wq->wlhashmask], kqwl, hash);
				wq->kevent_mode = true;
				mtx_unlock(&wq->mtx);
				flags &= ~KEVENT_FLAG_DYNAMIC_KQ_MUST_NOT_EXIST;
			}
		}
		sx_xunlock(&wq->kq_sx);
		if (error != 0)
			return (error);
	}
	if (flags & KEVENT_FLAG_DYNAMIC_KQ_MUST_NOT_EXIST) {
		kqwl_rele(td, kqwl);
		return (EEXIST);
	}
	*kqwlp = kqwl;
	return (0);
}

/* KEVENT_FLAG_WORKQ: the process's workqueue kqueue, referenced. */
int
darwin_kqwl_workq_fp(struct thread *td, struct file **fpp)
{
	struct darwin_wq *wq = darwin_proc_get_wq(td->td_proc);
	struct darwin_kqwl *kqwl;
	int error = 0;

	if (!darwin_kqwl_ready || wq == NULL)
		return (EINVAL);
	mtx_lock(&wq->mtx);
	kqwl = wq->wqkq;
	mtx_unlock(&wq->mtx);
	if (kqwl == NULL) {
		sx_xlock(&wq->kq_sx);
		if (wq->wqkq == NULL &&
		    (error = kqwl_create(td, wq, 0, &kqwl)) == 0) {
			mtx_lock(&wq->mtx);
			wq->wqkq = kqwl;
			wq->kevent_mode = true;
			mtx_unlock(&wq->mtx);
		}
		kqwl = wq->wqkq;
		sx_xunlock(&wq->kq_sx);
		if (error != 0)
			return (error);
		wq_kick(wq);		/* an idle worker, ready for its events */
	}
	if (!fhold(kqwl->fp))
		return (EBADF);
	*fpp = kqwl->fp;
	return (0);
}

/* Process exit or exec (single-threaded): all the kqueues go. */
void
kqwl_free_all(struct thread *td, struct darwin_wq *wq)
{
	struct darwin_kqwl *kqwl;
	u_long i;

	for (;;) {
		mtx_lock(&wq->mtx);
		kqwl = wq->wqkq;
		wq->wqkq = NULL;
		for (i = 0; kqwl == NULL && wq->wlhash != NULL &&
		    i <= wq->wlhashmask; i++)
			if ((kqwl = LIST_FIRST(&wq->wlhash[i])) != NULL)
				LIST_REMOVE(kqwl, hash);
		if (kqwl != NULL) {
			kqwl->dead = true;
			if (kqwl->req.queued) {
				TAILQ_REMOVE(&wq->reqs, &kqwl->req, link);
				kqwl->req.queued = false;
			}
		}
		mtx_unlock(&wq->mtx);
		if (kqwl == NULL)
			break;
		kqwl_destroy(td, kqwl);
	}
	if (wq->wlhash != NULL)
		hashdestroy(wq->wlhash, M_DARWIN_WQ, wq->wlhashmask);
	wq->wlhash = NULL;
	if (wq->mon_fp != NULL)
		fdrop(wq->mon_fp, td);
	wq->mon_fp = NULL;
}

/* Whether kqwl needs a servicer now (wq->mtx held). */
bool
kqwl_wants_thread(struct darwin_kqwl *kqwl)
{

	mtx_assert(&kqwl->wq->mtx, MA_OWNED);
	if (kqwl->dead || kqwl->servicer != NULL || kqwl->req.queued)
		return (false);
	if (kqwl->id != 0 && kqwl->owner != 0)
		return (false);		/* the owner drains it */
	return (kqwl->treq_active || kqwl->kq->kq_count > 0);
}

/* ---- EVFILT_WORKLOOP ---- */

enum { WL_ATTACH, WL_TOUCH, WL_DROP };

static struct darwin_wlknote *
wl_find(struct darwin_kqwl *kqwl, uint64_t ident)
{
	struct darwin_wlknote *kn;

	if (ident == kqwl->id)
		return (kqwl->treq);
	LIST_FOREACH(kn, &kqwl->knotes, link)
		if (kn->ident == ident)
			return (kn);
	return (NULL);
}

/* xnu's filt_wlattach checks. */
static int
wl_attach_check(struct darwin_kqwl *kqwl, const struct darwin_kevent_qos *kev)
{

	switch (kev->fflags & NOTE_WL_COMMANDS_MASK) {
	case NOTE_WL_THREAD_REQUEST:
		if (kev->ident != kqwl->id)
			return (EINVAL);
		if (wq_pp_qos((uint32_t)kev->qos) == THREAD_QOS_UNSPECIFIED)
			return (ERANGE);
		return (0);
	case NOTE_WL_SYNC_WAIT:
	case NOTE_WL_SYNC_WAKE:
		if (kev->ident == kqwl->id || (kev->flags & D_EV_DISABLE) == 0 ||
		    (kev->fflags & NOTE_WL_END_OWNERSHIP) != 0)
			return (EINVAL);
		return (0);
	case NOTE_WL_SYNC_IPC:
		if ((kev->flags & D_EV_DISABLE) == 0 || (kev->fflags &
		    (NOTE_WL_UPDATE_QOS | NOTE_WL_DISCOVER_OWNER)) != 0)
			return (EINVAL);
		return (0);
	default:
		return (EINVAL);
	}
}

/* xnu's filt_wlvalidate_kev_flags, for a touch or a drop of kn. */
static int
wl_validate(struct darwin_wlknote *kn, const struct darwin_kevent_qos *kev)
{
	uint32_t new = kev->fflags & NOTE_WL_COMMANDS_MASK;
	uint32_t sav = kn->sfflags & NOTE_WL_COMMANDS_MASK;

	if ((kev->fflags & NOTE_WL_DISCOVER_OWNER) &&
	    (kev->flags & D_EV_DELETE))
		return (EINVAL);
	if (kev->fflags & NOTE_WL_UPDATE_QOS) {
		if ((kev->flags & D_EV_DELETE) || sav != NOTE_WL_THREAD_REQUEST)
			return (EINVAL);
		if (wq_pp_qos((uint32_t)kev->qos) == THREAD_QOS_UNSPECIFIED)
			return (ERANGE);
	}
	switch (new) {
	case NOTE_WL_THREAD_REQUEST:
		if (sav != NOTE_WL_THREAD_REQUEST)
			return (EINVAL);
		break;
	case NOTE_WL_SYNC_WAIT:
		if (kev->fflags & NOTE_WL_END_OWNERSHIP)
			return (EINVAL);
		/* FALLTHROUGH */
	case NOTE_WL_SYNC_WAKE:
		if ((sav & (NOTE_WL_SYNC_WAIT | NOTE_WL_SYNC_WAKE)) == 0)
			return (EINVAL);
		if ((kev->flags & (D_EV_ENABLE | D_EV_DELETE)) == D_EV_ENABLE)
			return (EINVAL);
		break;
	case NOTE_WL_SYNC_IPC:
		if (sav != NOTE_WL_SYNC_IPC)
			return (EINVAL);
		if ((kev->flags & (D_EV_ENABLE | D_EV_DELETE)) == D_EV_ENABLE)
			return (EINVAL);
		break;
	default:
		return (EINVAL);
	}
	return (0);
}

/*
 * xnu's filt_wlupdate (kqwl->sx held): the debounce against the user's
 * word at EV_EXTIDX_WL_ADDR, a new owner, and the knote's flags for a
 * touch or drop (kn is NULL on attach).  Returns 0, ESTALE, EFAULT or
 * EOWNERDEAD.
 */
static int
wl_update(struct darwin_kqwl *kqwl, struct darwin_wlknote *kn,
    struct darwin_kevent_qos *kev, int op)
{
	struct darwin_wq *wq = kqwl->wq;
	uint64_t uaddr = kev->ext[EV_EXTIDX_WL_ADDR];
	uint64_t mask = kev->ext[EV_EXTIDX_WL_MASK];
	uint64_t kdata = kev->ext[EV_EXTIDX_WL_VALUE];
	mach_port_name_t name;
	lwpid_t cur, new, tid;
	int64_t udata;
	pid_t pid;
	bool wake = false;
	int error = 0;

	sx_assert(&kqwl->sx, SA_XLOCKED);
	cur = new = kqwl->owner;		/* only changed under sx */
	if (uaddr != 0) {
		if (fueword64((void *)(uintptr_t)uaddr, &udata) != 0)
			return (EFAULT);
		kev->ext[EV_EXTIDX_WL_VALUE] = (uint64_t)udata;
		if (((uint64_t)udata & mask) != (kdata & mask))
			error = ESTALE;
		else if (kev->fflags & NOTE_WL_DISCOVER_OWNER) {
			/*
			 * the drain lock's owner: a thread port name, its low
			 * two bits borrowed for flags; they are put back as
			 * xnu's ipc_entry_name_mask (names end in 0b11)
			 */
			name = (mach_port_name_t)udata & ~0x3u;
			if (name != 0) {
				name |= 0x3;
				if (mach_darwin_port_to_thread(name, &pid,
				    &tid) != 0 || pid != curproc->p_pid)
					return (EOWNERDEAD);
				new = tid;
			}
		}
	}
	if ((kev->fflags & NOTE_WL_END_OWNERSHIP) && new == curthread->td_tid)
		new = 0;
	mtx_lock(&wq->mtx);
	if (error == 0 && kn != NULL) {
		if (op == WL_TOUCH) {
			kn->sfflags = (kn->sfflags & ~NOTE_WL_UPDATES_MASK) |
			    kev->fflags;
			wake = (kev->fflags & NOTE_WL_SYNC_WAKE) != 0;
		} else if (op == WL_DROP && (kn->sfflags &
		    (NOTE_WL_SYNC_WAIT | NOTE_WL_SYNC_WAKE)) ==
		    NOTE_WL_SYNC_WAIT) {
			kn->sfflags |= NOTE_WL_SYNC_WAKE;
			wake = true;
		}
		if (wake && kn->waiter != NULL)
			wakeup(kn);
	}
	if (kqwl->servicer != NULL && new == kqwl->servicer->tid)
		new = 0;			/* the servicer is no owner */
	if (new != cur) {
		kqwl->owner = new;
		if (new == 0)
			(void)wq_kqwl_redrive(wq, kqwl);
	}
	mtx_unlock(&wq->mtx);
	return (error);
}

/*
 * One EVFILT_WORKLOOP change, as xnu's kevent_register with the filt_wl*
 * operations.  Returns the change's error (0: none).  A NOTE_WL_SYNC_WAIT
 * that must wait sets *waitp, the knote's waiter set, if may_wait (xnu
 * waits only for the last change of a KEVENT_FLAG_ERROR_EVENTS call);
 * otherwise it fails with ENOTSUP, as xnu's.
 */
static int
wl_register(struct darwin_kqwl *kqwl, struct darwin_kevent_qos *kev,
    bool may_wait, struct darwin_wlknote **waitp)
{
	struct darwin_wq *wq = kqwl->wq;
	struct darwin_wlknote *kn, *nkn, *dead = NULL;
	uint16_t uflags = kev->flags;
	uint32_t cmd = kev->fflags & NOTE_WL_COMMANDS_MASK;
	bool wait = false;
	int error;

	*waitp = NULL;
	if (kev->flags & D_EV_DELETE)		/* delete and disable win */
		kev->flags &= ~D_EV_ADD;
	if (kev->flags & D_EV_DISABLE)
		kev->flags &= ~D_EV_ENABLE;
	nkn = malloc(sizeof(*nkn), M_DARWIN_WQ, M_WAITOK | M_ZERO);
	sx_xlock(&kqwl->sx);
	kn = wl_find(kqwl, kev->ident);
	if (kn == NULL && (kev->flags & D_EV_ADD) == 0) {
		/* xnu: EV_ADD | EV_DELETE is a delete that doesn't mind */
		error = (uflags & (D_EV_ADD | D_EV_DELETE)) ==
		    (D_EV_ADD | D_EV_DELETE) ? 0 : ENOENT;
	} else if (kn == NULL) {
		/* attach */
		error = wl_attach_check(kqwl, kev);
		if (error == 0 && cmd != NOTE_WL_SYNC_IPC)
			error = wl_update(kqwl, NULL, kev, WL_ATTACH);
		if (error == 0) {
			kn = nkn;
			nkn = NULL;
			kn->ident = kev->ident;
			kn->flags = kev->flags & ~D_EV_ERROR;
			kn->sfflags = kev->fflags;
			kn->qos = kev->qos;
			kn->udata = kev->udata;
			memcpy(kn->ext, kev->ext, sizeof(kn->ext));
			mtx_lock(&wq->mtx);
			if (cmd == NOTE_WL_THREAD_REQUEST) {
				kn->flags |= D_EV_CLEAR;
				kqwl->treq = kn;
				kqwl->treq_active = true;
				(void)wq_kqwl_redrive(wq, kqwl);
			} else
				LIST_INSERT_HEAD(&kqwl->knotes, kn, link);
			wait = cmd == NOTE_WL_SYNC_WAIT;
			if (wait && may_wait)
				kn->waiter = curthread;
			mtx_unlock(&wq->mtx);
		}
	} else if (kev->flags & D_EV_DELETE) {
		/* drop */
		error = wl_validate(kn, kev);
		if (error == 0 && cmd != NOTE_WL_SYNC_IPC)
			error = wl_update(kqwl, kn, kev, WL_DROP);
		if (error == 0) {
			mtx_lock(&wq->mtx);
			if (kn == kqwl->treq) {
				kqwl->treq = NULL;
				kqwl->treq_active = false;
			} else
				LIST_REMOVE(kn, link);
			if (kn->waiter != NULL) {
				kn->dropped = true;	/* the waiter frees it */
				wakeup(kn);
			} else
				dead = kn;
			mtx_unlock(&wq->mtx);
		}
	} else {
		/* touch */
		error = wl_validate(kn, kev);
		if (error == 0 && cmd != NOTE_WL_SYNC_IPC)
			error = wl_update(kqwl, kn, kev, WL_TOUCH);
		if (error == 0) {
			mtx_lock(&wq->mtx);
			kn->udata = kev->udata;
			memcpy(kn->ext, kev->ext, sizeof(kn->ext));
			if (kn == kqwl->treq) {
				if (kev->fflags & NOTE_WL_UPDATE_QOS)
					kn->qos = kev->qos;
				kqwl->treq_active = true;
				(void)wq_kqwl_redrive(wq, kqwl);
			}
			wait = cmd == NOTE_WL_SYNC_WAIT &&
			    (kn->sfflags & NOTE_WL_SYNC_WAKE) == 0;
			if (wait && may_wait)
				kn->waiter = curthread;
			mtx_unlock(&wq->mtx);
		}
	}
	if (wait) {
		if (may_wait)
			*waitp = kn;
		else
			error = ENOTSUP;
	}
	if (error == ESTALE && (kev->fflags & NOTE_WL_IGNORE_ESTALE))
		error = 0;
	sx_xunlock(&kqwl->sx);
	free(nkn, M_DARWIN_WQ);
	free(dead, M_DARWIN_WQ);
	return (error);
}

/* Wait for NOTE_WL_SYNC_WAKE on kn, or its deletion; EINTR if a signal. */
static int
wl_wait(struct darwin_kqwl *kqwl, struct darwin_wlknote *kn)
{
	struct darwin_wq *wq = kqwl->wq;
	bool dropped;
	int error = 0;

	mtx_lock(&wq->mtx);
	while ((kn->sfflags & NOTE_WL_SYNC_WAKE) == 0 && !kn->dropped &&
	    error == 0)
		error = msleep(kn, &wq->mtx, PCATCH, "wlsync", 0);
	kn->waiter = NULL;
	dropped = kn->dropped;
	mtx_unlock(&wq->mtx);
	if (dropped)
		free(kn, M_DARWIN_WQ);
	return (error != 0 ? EINTR : 0);
}

/* ---- kevent calls on a kqwl ---- */

/*
 * kqwl's events for its servicer, out to events: a workloop's thread
 * request first (once, being EV_CLEAR, and not while a thread owns the
 * workloop), then its kqueue's.
 */
static int
kqwl_poll(struct thread *td, struct darwin_kqwl *kqwl, uint64_t events,
    int nevents, int *np)
{
	struct darwin_wq *wq = kqwl->wq;
	struct darwin_kevent_qos kev;
	struct darwin_wlknote *kn;
	bool tr = false;
	int n = 0, got = 0, error;

	*np = 0;
	if (nevents <= 0)
		return (0);
	if (kqwl->id != 0) {
		mtx_lock(&wq->mtx);
		if ((kn = kqwl->treq) != NULL && kqwl->treq_active &&
		    kqwl->owner == 0) {
			memset(&kev, 0, sizeof(kev));
			kev.ident = kn->ident;
			kev.filter = D_EVFILT_WORKLOOP;
			kev.flags = kn->flags;
			kev.qos = kn->qos;
			kev.udata = kn->udata;
			kev.fflags = kn->sfflags;
			memcpy(kev.ext, kn->ext, sizeof(kev.ext));
			kqwl->treq_active = false;
			tr = true;
		}
		mtx_unlock(&wq->mtx);
		if (tr) {
			error = copyout(&kev, (void *)(uintptr_t)events,
			    sizeof(kev));
			if (error != 0) {
				mtx_lock(&wq->mtx);
				if (kqwl->treq != NULL)
					kqwl->treq_active = true;
				mtx_unlock(&wq->mtx);
				return (error);
			}
			n = 1;
		}
	}
	error = darwin_kevent_file(td, kqwl->fp, NULL, 0, events + n * KEV_SIZE,
	    nevents - n, KEVENT_FLAG_IMMEDIATE, &got);
	*np = n + got;
	return (error);
}

/*
 * kevent_qos on kqwl: the changes (in kernel memory) in order, the
 * EVFILT_WORKLOOP ones here and runs of the others on the kqueue, their
 * errors out to events; then, unless ERROR_EVENTS, the pending events if
 * the caller is its servicer (only the bound thread takes a kqwl's
 * events, as xnu's).  *np: the events written.
 */
static int
kqwl_kevent(struct thread *td, struct darwin_kqwl *kqwl,
    struct darwin_kevent_qos *ch, int nch, uint64_t events, int nevents,
    u_int flags, bool servicer, int *np)
{
	struct darwin_wlknote *wkn;
	bool errors_only = (flags & KEVENT_FLAG_ERROR_EVENTS) != 0;
	int i, j, n = 0, got, error = 0, kerr;

	for (i = 0; i < nch && error == 0; i = j) {
		if (ch[i].filter != D_EVFILT_WORKLOOP) {
			for (j = i; j < nch && ch[j].filter != D_EVFILT_WORKLOOP;
			    j++)
				continue;
			error = darwin_kevent_file(td, kqwl->fp, &ch[i], j - i,
			    events + n * KEV_SIZE, nevents - n,
			    KEVENT_FLAG_IMMEDIATE | KEVENT_FLAG_ERROR_EVENTS, &got);
			n += got;
			continue;
		}
		j = i + 1;
		if (kqwl->id == 0)
			kerr = EINVAL;		/* not on the workqueue kqueue */
		else {
			kerr = wl_register(kqwl, &ch[i], j == nch &&
			    errors_only && n < nevents, &wkn);
			if (kerr == 0 && wkn != NULL)
				kerr = wl_wait(kqwl, wkn);
		}
		if (kerr == 0 && (ch[i].flags & D_EV_RECEIPT) == 0)
			continue;
		if (n >= nevents) {
			if (kerr != 0)
				error = kerr;	/* no room: the call's error */
			continue;
		}
		ch[i].flags |= D_EV_ERROR;
		ch[i].data = darwin_errno(kerr);
		error = copyout(&ch[i], (void *)(uintptr_t)(events +
		    n * KEV_SIZE), KEV_SIZE);
		if (error == 0)
			n++;
	}
	if (error == 0 && !errors_only && servicer && n < nevents) {
		error = kqwl_poll(td, kqwl, events + n * KEV_SIZE, nevents - n,
		    &got);
		n += got;
	}
	*np = n;
	return (error);
}

/*
 * A servicer's changes and new events, on its stack (xnu workq_kevent):
 * the list below its pthread_t, Mach messages in the data area below it,
 * a workloop's id in that area's top 8 bytes.  Errors are squashed into
 * no events, as xnu's.
 */
static int
kqwl_servicer_kevent(struct thread *td, struct darwin_kqwl *kqwl,
    struct darwin_wqthread *wt, struct darwin_kevent_qos *ch, int nch)
{
	uint64_t list = wq_kevent_list(wt), data = list - WQ_KEVENT_DATA_SIZE;
	uint64_t size = WQ_KEVENT_DATA_SIZE;
	bool buf;
	int n, error;

	if (kqwl->id != 0) {
		size -= sizeof(uint64_t);
		if (copyout(&kqwl->id, (void *)(uintptr_t)(data + size),
		    sizeof(uint64_t)) != 0)
			return (0);
	}
	buf = mach_kevent_data_begin(data, size) == 0;
	error = kqwl_kevent(td, kqwl, ch, nch, list, WQ_KEVENT_LIST_LEN,
	    KEVENT_FLAG_IMMEDIATE, true, &n);
	if (buf)
		(void)mach_kevent_data_end();
	return (error == 0 ? n : 0);
}

/* A servicer coming out: its events (the count). */
int
kqwl_upcall_events(struct thread *td, struct darwin_wqthread *wt,
    struct darwin_kqwl *kqwl)
{

	return (kqwl_servicer_kevent(td, kqwl, wt, NULL, 0));
}

/*
 * WQOPS_THREAD_KEVENT_RETURN, _WORKLOOP_RETURN: the servicer's changes
 * (from its event list), then its next events (*np).
 */
int
kqwl_thread_return(struct thread *td, struct darwin_kqwl *kqwl,
    uint64_t changes, int nchanges, struct darwin_wqthread *wt, int *np)
{
	struct darwin_kevent_qos *ch = NULL;
	int error;

	*np = 0;
	if (changes == 0 || nchanges < 0)
		nchanges = 0;
	if (nchanges > WQ_KEVENT_LIST_LEN)
		return (EINVAL);
	if (nchanges > 0) {
		ch = malloc(nchanges * KEV_SIZE, M_DARWIN_WQ, M_WAITOK);
		error = copyin((void *)(uintptr_t)changes, ch,
		    nchanges * KEV_SIZE);
		if (error != 0) {
			free(ch, M_DARWIN_WQ);
			return (error);
		}
	}
	*np = kqwl_servicer_kevent(td, kqwl, wt, ch, nchanges);
	free(ch, M_DARWIN_WQ);
	return (0);
}

/* bsd/pthread/workqueue_syscalls.h */
#define	KQ_WORKLOOP_CREATE			0x01
#define	KQ_WORKLOOP_DESTROY			0x02
#define	KQ_WORKLOOP_CREATE_SCHED_PRI		0x01
#define	KQ_WORKLOOP_CREATE_SCHED_POL		0x02
#define	KQ_WORKLOOP_CREATE_CPU_PERCENT		0x04
#define	KQ_WORKLOOP_CREATE_WORK_INTERVAL	0x08
#define	KQ_WORKLOOP_CREATE_WITH_BOUND_THREAD	0x10

struct kqueue_workloop_params {
	int32_t		kqwlp_version;	/* its size */
	int32_t		kqwlp_flags;
	uint64_t	kqwlp_id;
	int32_t		kqwlp_sched_pri;
	int32_t		kqwlp_sched_pol;
	int32_t		kqwlp_cpu_percent;
	int32_t		kqwlp_cpu_refillms;
	uint32_t	kqwl_wi_port;
} __packed;

/*
 * kqueue_workloop_ctl(cmd, options, params, size) (530): libpthread's
 * _pthread_workloop_create/_destroy, for a dispatch workloop with
 * attributes (a scheduler priority, a policy, a CPU limit, a work
 * interval: IOHID's event workloop has them).  CREATE makes workloop id
 * up front (EEXIST if it is there), held until DESTROY.  The attributes
 * are checked as xnu checks them and otherwise not applied: servicers
 * run as any other.  A bound thread is ENOTSUP, as on an xnu without
 * the boot-arg.  Without this, libdispatch's fallback sends such a
 * workloop through a pthread root queue, where its sources' invoke reads
 * the anonymous wlh as a workloop (WindowServer died in
 * _dispatch_source_invoke).
 */
int
darwin_kqueue_workloop_ctl(struct thread *td, void *argp)
{
	register_t *a = argp;
	struct kqueue_workloop_params params;
	struct darwin_kqwl *kqwl;
	struct darwin_wq *wq;
	size_t sz = (size_t)a[3];
	bool drop = false;
	int error;

	if (!darwin_kqwl_ready)
		return (ENOTSUP);
	if (sz < sizeof(params.kqwlp_version))
		return (EINVAL);
	memset(&params, 0, sizeof(params));
	if ((error = copyin((void *)a[2], &params, MIN(sizeof(params), sz))) != 0)
		return (error);
	if (params.kqwlp_version != (int)sz)
		return (EINVAL);
	if ((wq = darwin_proc_get_wq(td->td_proc)) == NULL) {
		if ((error = darwin_workq_open(td, NULL)) != 0)
			return (error);
		if ((wq = darwin_proc_get_wq(td->td_proc)) == NULL)
			return (EINVAL);
	}
	switch (a[0]) {
	case KQ_WORKLOOP_CREATE:
		if (params.kqwlp_flags == 0 || params.kqwlp_id == 0)
			return (EINVAL);
		if ((params.kqwlp_flags & KQ_WORKLOOP_CREATE_SCHED_PRI) &&
		    (params.kqwlp_sched_pri < 1 || params.kqwlp_sched_pri > 63))
			return (EINVAL);
		if ((params.kqwlp_flags & KQ_WORKLOOP_CREATE_CPU_PERCENT) &&
		    (params.kqwlp_cpu_percent <= 0 ||
		    params.kqwlp_cpu_percent > 100 ||
		    params.kqwlp_cpu_refillms <= 0 ||
		    params.kqwlp_cpu_refillms > 0x00ffffff))
			return (EINVAL);
		if (params.kqwlp_flags & KQ_WORKLOOP_CREATE_WITH_BOUND_THREAD)
			return (ENOTSUP);
		error = kqwl_lookup(td, wq, params.kqwlp_id,
		    KEVENT_FLAG_WORKLOOP | KEVENT_FLAG_DYNAMIC_KQ_MUST_NOT_EXIST,
		    &kqwl);
		if (error != 0)
			return (error);
		/* the lookup's reference is the create's now */
		mtx_lock(&wq->mtx);
		kqwl->params = params.kqwlp_flags;
		mtx_unlock(&wq->mtx);
		break;
	case KQ_WORKLOOP_DESTROY:
		error = kqwl_lookup(td, wq, params.kqwlp_id,
		    KEVENT_FLAG_WORKLOOP | KEVENT_FLAG_DYNAMIC_KQ_MUST_EXIST,
		    &kqwl);
		if (error != 0)
			return (error);
		mtx_lock(&wq->mtx);
		if (kqwl->params != 0 && !kqwl->params_released) {
			kqwl->params_released = true;
			drop = true;
		} else
			error = EINVAL;
		mtx_unlock(&wq->mtx);
		if (drop)
			kqwl_rele(td, kqwl);	/* the create's */
		kqwl_rele(td, kqwl);
		break;
	default:
		return (EINVAL);
	}
	if (error == 0)
		td->td_retval[0] = 0;
	return (error);
}

/*
 * kevent_id(id, changelist, nchanges, eventlist, nevents, data_out,
 * data_available, flags) (375): kevent_qos on workloop id.
 */
int
darwin_kevent_id(struct thread *td, void *argp)
{
	register_t *a = argp;
	struct darwin_wq *wq = darwin_proc_get_wq(td->td_proc);
	struct darwin_kevent_qos *ch = NULL;
	struct darwin_kqwl *kqwl;
	uint64_t id = (uint64_t)a[0], data_out = (uint64_t)a[5];
	uint64_t *data_avail = (void *)a[6];
	uint64_t size = 0, resid;
	int nch = (int)a[2], nevents = (int)a[4], n = 0, error;
	u_int flags = (u_int)a[7];
	bool buf, servicer;

	if (!darwin_kqwl_ready || wq == NULL || id == 0 ||
	    (flags & ~KEVENT_ID_FLAGS) != 0 ||
	    (flags & KEVENT_FLAG_WORKLOOP) == 0 ||
	    nch < 0 || nch > KQWL_MAX_CHANGES || nevents < 0)
		return (EINVAL);
	if (nch > 0) {
		ch = malloc(nch * KEV_SIZE, M_DARWIN_WQ, M_WAITOK);
		error = copyin((void *)a[1], ch, nch * KEV_SIZE);
		if (error != 0)
			goto out;
	}
	if (data_out != 0 && data_avail != NULL &&
	    (flags & KEVENT_FLAG_STACK_DATA) == 0 &&
	    (error = copyin(data_avail, &size, sizeof(size))) != 0)
		goto out;
	if ((error = kqwl_lookup(td, wq, id, flags, &kqwl)) != 0)
		goto out;
	mtx_lock(&wq->mtx);
	servicer = kqwl->servicer != NULL && kqwl->servicer->td == td;
	mtx_unlock(&wq->mtx);
	buf = mach_kevent_data_begin(data_out, size) == 0;
	error = kqwl_kevent(td, kqwl, ch, nch, (uint64_t)a[3], nevents, flags,
	    servicer, &n);
	if (buf) {
		resid = mach_kevent_data_end();
		if (size != 0 && resid != size)
			(void)copyout(&resid, data_avail, sizeof(resid));
	}
	kqwl_rele(td, kqwl);
	wq_kick(wq);
out:
	free(ch, M_DARWIN_WQ);
	if (error == 0)
		td->td_retval[0] = n;
	return (error);
}
