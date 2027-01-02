/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Darwin's pthread workqueue: the kernel's pool of worker threads behind
 * libdispatch's global queues (workq_open 367, workq_kernreturn 368), as
 * xnu's bsd/pthread/pthread_workqueue.c and libpthread's
 * kern/kern_support.c present it to user space:
 *
 *  - WQOPS_QUEUE_REQTHREADS asks for n threads at a QoS, overcommit (always
 *    granted, up to WORKQUEUE_MAXTHREADS) or constrained (granted while
 *    fewer than one running thread per CPU and fewer than
 *    max(WORKQUEUE_MAXTHREADS / 8, ncpus * WORKQUEUE_CONSTRAINED_FACTOR)
 *    constrained threads are out);
 *  - WQOPS_QUEUE_REQTHREADS2 asks for one thread of the cooperative pool
 *    (Swift concurrency's, libdispatch's cooperative root queues), its own
 *    admission (xnu's workq_cooperative_allowance): granted while fewer
 *    than ncpus cooperative workers run, or none runs in the request's QoS
 *    bucket, or fewer than ncpus run at its QoS or above; the worker comes
 *    out with WQ_FLAG_THREAD_COOPERATIVE;
 *  - a worker enters user space at the wqthread function given to
 *    bsdthread_register: x0 its pthread_t, x1 its thread port, x2 its stack
 *    bottom, x3 the kevent list, x4 the upcall flags (QoS, overcommit,
 *    NEWSPI, REUSE or TSD_BASE_SET, KEVENT, WORKLOOP, EVENT_MANAGER), x5
 *    the event count, sp the stack top; its stack is the kernel's: guard
 *    page, 512 KiB stack, then the pthread_t PTHREAD_T_OFFSET in;
 *  - a kevent workqueue or workloop kqueue with events (darwin_kqwl.c)
 *    asks for a servicer here; that worker comes out with the events, and
 *    WQOPS_THREAD_KEVENT_RETURN or _WORKLOOP_RETURN brings its changes
 *    back and hands it more events, or lets it go as THREAD_RETURN;
 *  - WQOPS_THREAD_RETURN hands the next request straight to the returning
 *    thread, or parks it; an idle thread is reused, or after the pool
 *    window (5 s) is sent back with nkevents WORKQ_EXIT_THREAD_NKEVENT to
 *    exit; workers run with all signals blocked but the synchronous ones
 *    (xnu's workq_threadmask).
 *
 * Like xnu, workers are made by a thread of the process and start parked
 * in the kernel (the fork callout); a constrained request held back while
 * all CPUs' worth of workers run is looked at again by a timer (200 us,
 * backing off to 50 ms), which wakes an idle worker, and one idle worker
 * is kept while requests wait (always, once kevent or workloop kqueues
 * exist) so that there is always one to wake.
 *
 * Differences that are this port's: no QoS buckets outside the cooperative
 * pool (running workers of
 * any QoS count against every request; requests are served by QoS, then
 * overcommit first; kevent and workloop servicers are never held back),
 * no scheduler callbacks (a worker counts as running unless it is asleep
 * when admission is decided), idle threads past one all retire after the
 * window rather than on xnu's decaying schedule, and an idle thread's
 * stack isn't marked reusable.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/callout.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/mutex.h>
#include <sys/event.h>
#include <sys/priv.h>
#include <sys/proc.h>
#include <sys/queue.h>
#include <sys/sbuf.h>
#include <sys/sched.h>
#include <sys/selinfo.h>
#include <sys/eventvar.h>
#include <sys/signalvar.h>
#include <sys/smp.h>
#include <sys/sx.h>
#include <sys/syscallsubr.h>
#include <sys/sysctl.h>

#include <vm/vm.h>
#include <vm/vm_param.h>
#include <vm/pmap.h>
#include <vm/vm_map.h>

#include <machine/frame.h>
#include <machine/pcb.h>

#include <compat/darwin/darwin.h>
#include <compat/darwin/darwin_workq.h>

MALLOC_DEFINE(M_DARWIN_WQ, "darwin_workq", "Darwin workqueues");

/* bsd/pthread/workqueue_syscalls.h */
#define	WQOPS_THREAD_RETURN		0x004
#define	WQOPS_QUEUE_NEWSPISUPP		0x010
#define	WQOPS_QUEUE_REQTHREADS		0x020
#define	WQOPS_QUEUE_REQTHREADS2		0x030
#define	WQOPS_THREAD_KEVENT_RETURN	0x040
#define	WQOPS_SET_EVENT_MANAGER_PRIORITY 0x080
#define	WQOPS_THREAD_WORKLOOP_RETURN	0x100
#define	WQOPS_SHOULD_NARROW		0x200
#define	WQOPS_SETUP_DISPATCH		0x400
#define	WORKQ_DISPATCH_MIN_SUPPORTED_VERSION 1
#define	WORKQ_DISPATCH_SUPPORTED_FLAGS	0
struct workq_dispatch_config {
	uint32_t wdc_version;
	uint32_t wdc_flags;
	uint64_t wdc_queue_serialno_offs;
	uint64_t wdc_queue_label_offs;
} __packed __aligned(4);

/* bsd/pthread/workqueue_internal.h, libpthread kern_internal.h, ... */
#define	WORKQUEUE_MAXTHREADS		512
#define	WORKQUEUE_CONSTRAINED_FACTOR	5
#define	WQ_STALLED_WINDOW_USECS		200
#define	WQ_REDUCE_POOL_WINDOW_USECS	5000000
#define	WQ_MAX_TIMER_INTERVAL_USECS	50000
#define	WORKQ_EXIT_THREAD_NKEVENT	(-1)
#define	C_WORKQ_STK_ALIGN		16

/* bsd/pthread/priority_private.h, osfmk/mach/thread_policy.h */
#define	_PTHREAD_PRIORITY_FLAGS_MASK		0xff000000u
#define	_PTHREAD_PRIORITY_OVERCOMMIT_FLAG	0x80000000u
#define	_PTHREAD_PRIORITY_SCHED_PRI_FLAG	0x20000000u
#define	_PTHREAD_PRIORITY_SCHED_PRI_MASK	0x0000ffffu
#define	_PTHREAD_PRIORITY_EVENT_MANAGER_FLAG	0x02000000u
#define	_PTHREAD_PRIORITY_QOS_CLASS_MASK	0x003fff00u
#define	_PTHREAD_PRIORITY_VALID_QOS_CLASS_MASK	0x00003f00u
#define	_PTHREAD_PRIORITY_QOS_CLASS_SHIFT	8
#define	_PTHREAD_PRIORITY_PRIORITY_MASK		0x000000ffu
#define	THREAD_QOS_MIN_TIER_IMPORTANCE		(-15)

/* bsd/sys/signal.h: workq_threadmask, the signals a worker takes */
#define	WQ_THREAD_SIGNALS	{ SIGILL, SIGTRAP, SIGEMT, SIGFPE, SIGBUS, \
	SIGSEGV, SIGSYS, SIGPIPE, SIGKILL, SIGSTOP, SIGPROF }

/* A pthread priority's QoS class, or THREAD_QOS_UNSPECIFIED. */
int
wq_pp_qos(uint32_t pp)
{

	if ((pp & (_PTHREAD_PRIORITY_SCHED_PRI_FLAG |
	    _PTHREAD_PRIORITY_EVENT_MANAGER_FLAG)) != 0 ||
	    (pp & (_PTHREAD_PRIORITY_QOS_CLASS_MASK &
	    ~_PTHREAD_PRIORITY_VALID_QOS_CLASS_MASK)) != 0 ||
	    (pp & _PTHREAD_PRIORITY_VALID_QOS_CLASS_MASK) == 0)
		return (THREAD_QOS_UNSPECIFIED);
	return (ffs((pp & _PTHREAD_PRIORITY_QOS_CLASS_MASK) >>
	    _PTHREAD_PRIORITY_QOS_CLASS_SHIFT));
}

static int
pp_relpri(uint32_t pp)
{

	/* stored as relpri - 1 in a byte; 0 means 0 */
	return ((int)(int8_t)(pp & _PTHREAD_PRIORITY_PRIORITY_MASK) + 1);
}

static u_int wq_max_threads;
static u_int wq_max_constrained;

/* kern/kern_thr.c (kern.threads.max_threads_per_proc) */
extern int max_threads_per_proc;

void
darwin_workq_init(void)
{

	wq_max_threads = MIN(WORKQUEUE_MAXTHREADS, max_threads_per_proc - 20);
	wq_max_constrained = MAX(WORKQUEUE_MAXTHREADS / 8,
	    mp_ncpus * WORKQUEUE_CONSTRAINED_FACTOR);
}

/* kern.wq_max_threads, kern.wq_max_constrained_threads (darwin_sysctl.c) */
u_int
darwin_workq_max_threads(bool constrained)
{

	return (constrained ? wq_max_constrained : wq_max_threads);
}

static struct darwin_wqthread *
wq_find_thread(struct darwin_wq *wq, struct thread *td)
{
	struct darwin_wqthread *wt;

	mtx_assert(&wq->mtx, MA_OWNED);
	LIST_FOREACH(wt, &wq->threads, all)
		if (wt->td == td && wt->tid == td->td_tid)
			return (wt);
	return (NULL);
}

/*
 * xnu's workq_constrained_allowance(): how many more constrained requests
 * may run now.  self, if a constrained worker asking for itself, doesn't
 * count.
 */
static u_int
wq_constrained_allowance(struct darwin_wq *wq, struct darwin_wqthread *self)
{
	struct darwin_wqthread *wt;
	u_int scheduled = wq->nconstrained, active = 0;

	mtx_assert(&wq->mtx, MA_OWNED);
	if (self != NULL && self->constrained)
		scheduled--;
	if (scheduled >= wq_max_constrained)
		return (0);
	LIST_FOREACH(wt, &wq->threads, all)
		if (wt != self && wt->state == WQT_RUN && wt->td != NULL &&
		    !TD_ON_SLEEPQ(wt->td))
			active++;
	if ((u_int)mp_ncpus <= active)
		return (0);
	return (MIN((u_int)mp_ncpus - active, wq_max_constrained - scheduled));
}

/*
 * xnu's workq_cooperative_allowance(): whether a cooperative request at qos
 * may run now.  self, if a cooperative worker asking for itself, doesn't
 * count.
 */
static bool
wq_cooperative_allowance(struct darwin_wq *wq, int qos,
    struct darwin_wqthread *self)
{
	int n[WQ_COOP_BUCKETS], b, bucket = WQ_COOP_BUCKET(qos);
	u_int total = 0, above = 0;

	mtx_assert(&wq->mtx, MA_OWNED);
	memcpy(n, wq->ncoop, sizeof(n));
	if (self != NULL && self->cooperative)
		n[WQ_COOP_BUCKET(self->qos)]--;
	for (b = 0; b < WQ_COOP_BUCKETS; b++) {
		total += n[b];
		if (b >= bucket)
			above += n[b];
	}
	/* the pool isn't full; nothing serves this bucket; or room above */
	return (total < (u_int)mp_ncpus || n[bucket] == 0 ||
	    above < (u_int)mp_ncpus);
}

/* The highest request that may run now (one of its count), or NULL. */
static struct darwin_wqreq *
wq_select_request(struct darwin_wq *wq, struct darwin_wqthread *self)
{
	struct darwin_wqreq *req;
	int allowance = -1;

	TAILQ_FOREACH(req, &wq->reqs, link) {
		if (req->manager) {
			/* one event manager at a time, as xnu's bucket */
			if (wq->nmanager == 0 || (self != NULL && self->manager))
				return (req);
			continue;
		}
		if (req->overcommit)
			return (req);
		if (req->cooperative) {
			if (wq_cooperative_allowance(wq, req->qos, self))
				return (req);
			continue;
		}
		if (allowance < 0)
			allowance = wq_constrained_allowance(wq, self);
		if (allowance > 0)
			return (req);
	}
	return (NULL);
}

/*
 * Take one of req's count for wt, which is about to run it.  A kevent or
 * workloop request makes wt its kqueue's servicer.
 */
static void
wq_bind(struct darwin_wq *wq, struct darwin_wqthread *wt,
    struct darwin_wqreq *req)
{

	KASSERT(wt->kqwl == NULL, ("wq_bind: still servicing"));
	if (wt->constrained)
		wq->nconstrained--;
	if (wt->cooperative)
		wq->ncoop[WQ_COOP_BUCKET(wt->qos)]--;
	if (wt->manager)
		wq->nmanager--;
	wt->manager = req->manager;
	wt->cooperative = req->kind == WQR_THREADS && req->cooperative;
	wt->constrained = req->kind == WQR_THREADS && !req->overcommit &&
	    !req->manager && !req->cooperative;
	wt->qos = req->qos;
	if (wt->constrained)
		wq->nconstrained++;
	if (wt->cooperative)
		wq->ncoop[WQ_COOP_BUCKET(wt->qos)]++;
	if (wt->manager)
		wq->nmanager++;
	wt->state = WQT_RUN;
	if (req->kind != WQR_THREADS) {
		wt->upcall_flags = WQ_FLAG_THREAD_NEWSPI |
		    WQ_FLAG_THREAD_KEVENT | req->upcall |
		    (req->manager ? WQ_FLAG_THREAD_EVENT_MANAGER : 0) |
		    (req->kind == WQR_WORKLOOP ? WQ_FLAG_THREAD_WORKLOOP : 0);
		TAILQ_REMOVE(&wq->reqs, req, link);
		req->queued = false;
		wt->kqwl = req->kqwl;
		wt->nevents = 0;
		req->kqwl->servicer = wt;
		return;
	}
	wt->upcall_flags = WQ_FLAG_THREAD_NEWSPI |
	    (req->overcommit ? WQ_FLAG_THREAD_OVERCOMMIT : 0) |
	    (req->cooperative ? WQ_FLAG_THREAD_COOPERATIVE : 0) |
	    (req->manager ? WQ_FLAG_THREAD_EVENT_MANAGER : 0);
	if (--req->count == 0) {
		TAILQ_REMOVE(&wq->reqs, req, link);
		free(req, M_DARWIN_WQ);
	}
}

/* Queue req: the manager first, then by QoS, overcommit first at equal QoS. */
static void
wq_req_insert(struct darwin_wq *wq, struct darwin_wqreq *req)
{
	struct darwin_wqreq *r;

	TAILQ_FOREACH(r, &wq->reqs, link)
		if (req->manager || (!r->manager && (r->qos < req->qos ||
		    (r->qos == req->qos && req->overcommit))))
			break;
	if (r != NULL)
		TAILQ_INSERT_BEFORE(r, req, link);
	else
		TAILQ_INSERT_TAIL(&wq->reqs, req, link);
}

static void wq_timer_arm(struct darwin_wq *wq);

/*
 * Give requests to idle workers while they may run.  Whether a worker
 * should be made (no idle one, something waits) is returned.  Once a
 * process has kevent or workloop kqueues, one idle worker is kept ready:
 * their events come in from kqueue_task, which can't make threads.
 */
static bool
wq_dispatch(struct darwin_wq *wq)
{
	struct darwin_wqthread *wt;
	struct darwin_wqreq *req;

	mtx_assert(&wq->mtx, MA_OWNED);
	while ((wt = TAILQ_FIRST(&wq->idlelist)) != NULL &&
	    (req = wq_select_request(wq, NULL)) != NULL) {
		TAILQ_REMOVE(&wq->idlelist, wt, idle);
		wq->nidle--;
		wq_bind(wq, wt, req);
		wakeup(wt);
	}
	if (TAILQ_EMPTY(&wq->reqs))
		return (wq->kevent_mode && wq->nidle == 0 &&
		    wq->ncreating == 0 && !wq->exiting &&
		    wq->nthreads < (int)wq_max_threads);
	/* something waits: keep one idle worker, and look again soon */
	if (wq_select_request(wq, NULL) == NULL)
		wq_timer_arm(wq);
	return (wq->nidle == 0 && wq->nthreads + wq->ncreating <
	    (int)wq_max_threads && !wq->exiting);
}

static void
wq_timer(void *arg)
{
	struct darwin_wq *wq = arg;

	mtx_assert(&wq->mtx, MA_OWNED);
	(void)wq_dispatch(wq);
	if (TAILQ_EMPTY(&wq->reqs))
		wq->timer_usecs = 0;
}

static void
wq_timer_arm(struct darwin_wq *wq)
{

	if (callout_pending(&wq->timer) || wq->exiting)
		return;
	wq->timer_usecs = wq->timer_usecs == 0 ? WQ_STALLED_WINDOW_USECS :
	    MIN(wq->timer_usecs * 2, WQ_MAX_TIMER_INTERVAL_USECS);
	callout_reset_sbt(&wq->timer, ustosbt(wq->timer_usecs), 0, wq_timer,
	    wq, 0);
}

/* ---- the worker's user-space entry ---- */

/*
 * Where a kevent or workloop servicer's events go (xnu workq_kevent):
 * WQ_KEVENT_LIST_LEN kevent_qos_s right below the pthread_t, the data area
 * (WQ_KEVENT_DATA_SIZE) below them, its top 8 bytes the workloop's id.
 */
uint64_t
wq_kevent_list(struct darwin_wqthread *wt)
{

	return (wt->stackaddr + PAGE_SIZE + PTH_DEFAULT_STACKSIZE +
	    PTHREAD_T_OFFSET -
	    WQ_KEVENT_LIST_LEN * sizeof(struct darwin_kevent_qos));
}

static void
wq_set_frame(struct darwin_wqthread *wt, struct trapframe *tf, bool die)
{
	uint64_t wqthread, self, top, list = 0;
	uint32_t flags;
	int pthsize;

	darwin_wq_params(wt->wq->p, &wqthread, &pthsize, NULL);
	self = wt->stackaddr + PAGE_SIZE + PTH_DEFAULT_STACKSIZE +
	    PTHREAD_T_OFFSET;
	top = self & ~(uint64_t)(C_WORKQ_STK_ALIGN - 1);
	if (!die && wt->kqwl != NULL) {
		/* the stack starts below the events and their data */
		list = wq_kevent_list(wt);
		top = (list - WQ_KEVENT_DATA_SIZE) &
		    ~(uint64_t)(C_WORKQ_STK_ALIGN - 1);
	}
	/*
	 * xnu workq_setup_and_run: qos | PRIO_QOS always (no worker here is
	 * outside QoS), even for QOS_UNSPECIFIED, as for a new worker that dies
	 * idle before any request: _pthread_wqthread decodes the priority kind
	 * before it looks for the exit marker and traps if there is none.
	 */
	flags = wt->upcall_flags | WQ_FLAG_THREAD_NEWSPI | wt->qos |
	    WQ_FLAG_THREAD_PRIO_QOS;
	if (wt->first_use) {
		if (wt->td->td_pcb->pcb_tpidrro_el0 != 0)
			flags |= WQ_FLAG_THREAD_TSD_BASE_SET;
		wt->first_use = false;
	} else
		flags |= WQ_FLAG_THREAD_REUSE;

	memset(tf->tf_x, 0, sizeof(tf->tf_x));
	tf->tf_elr = wqthread;
	tf->tf_sp = top;
	tf->tf_lr = 0;
	tf->tf_x[0] = self;
	tf->tf_x[1] = wt->kport;
	tf->tf_x[2] = wt->stackaddr + PAGE_SIZE;	/* stack bottom */
	tf->tf_x[3] = list;				/* kevent list */
	tf->tf_x[4] = flags;
	tf->tf_x[5] = (uint64_t)(int64_t)(die ? WORKQ_EXIT_THREAD_NKEVENT :
	    list != 0 ? wt->nevents : 0);
	tf->tf_spsr &= PSR_DAIF;
}

static void
wq_sigmask_user(sigset_t *set)
{
	static const int sigs[] = WQ_THREAD_SIGNALS;
	u_int i;

	SIGFILLSET(*set);
	for (i = 0; i < nitems(sigs); i++)
		SIGDELSET(*set, sigs[i]);
}

/* curthread's mask: xnu's ~workq_threadmask (user), or all (parked). */
static void
wq_thread_sigmask(bool parked)
{
	sigset_t set;

	if (parked)
		SIGFILLSET(set);
	else
		wq_sigmask_user(&set);
	(void)kern_sigprocmask(curthread, SIG_SETMASK, &set, NULL, 0);
}

/*
 * Park wt (locked) until it has a request, or dies of idleness.  All
 * signals are blocked meanwhile, so that none picks an idle worker; only
 * a stop (ptrace, SIGSTOP, procstat) or exit ends the sleep early.  Then,
 * in a syscall (WQOPS_THREAD_RETURN), ERESTART: the stop is taken on the
 * way out and the call comes back here, wt still idle; a new worker, not
 * yet in user space (in_syscall false), suspends or exits in place, or,
 * with SIGKILL pending, leaves as DIE for user space, where it is taken.
 * Returns 0 with wt RUN or DIE, or ERESTART.
 */
static int
wq_park(struct darwin_wq *wq, struct darwin_wqthread *wt, bool in_syscall)
{
	struct proc *p = wq->p;
	bool kill;
	int error;

	mtx_assert(&wq->mtx, MA_OWNED);
	if (wt->state == WQT_IDLE) {
		mtx_unlock(&wq->mtx);
		wq_thread_sigmask(true);
		mtx_lock(&wq->mtx);
	}
	while (wt->state == WQT_IDLE) {
		error = msleep_sbt(wt, &wq->mtx, PCATCH, "wqidle",
		    ustosbt(WQ_REDUCE_POOL_WINDOW_USECS), 0, 0);
		if (wt->state != WQT_IDLE)
			break;
		if (error == EWOULDBLOCK) {
			/*
			 * idle for the window: go, but keep one (always, for
			 * kevent and workloop events: see wq_dispatch)
			 */
			if (wq->nidle > 1 || (TAILQ_EMPTY(&wq->reqs) &&
			    !wq->kevent_mode)) {
				TAILQ_REMOVE(&wq->idlelist, wt, idle);
				wq->nidle--;
				wt->state = WQT_DIE;
			}
			continue;
		}
		if (error != 0) {
			if (in_syscall)
				return (ERESTART);
			mtx_unlock(&wq->mtx);
			PROC_LOCK(p);
			(void)thread_suspend_check(0);	/* may not return */
			/*
			 * SIGKILL can't be blocked: with it pending every
			 * sleep ends at once, and it is taken only on the way
			 * to user space.  Go there, to die.  (A worker that
			 * parked again spun forever, unkillable, and kept the
			 * process and darwin.ko from going: 2026-12-13, amfid
			 * in the Apple jail when the jail was removed.)
			 */
			kill = (p->p_flag & P_WEXIT) != 0 ||
			    SIGISMEMBER(p->p_sigqueue.sq_signals, SIGKILL) ||
			    SIGISMEMBER(curthread->td_sigqueue.sq_signals,
			    SIGKILL);
			PROC_UNLOCK(p);
			mtx_lock(&wq->mtx);
			if (kill && wt->state == WQT_IDLE) {
				TAILQ_REMOVE(&wq->idlelist, wt, idle);
				wq->nidle--;
				wt->state = WQT_DIE;
			}
		}
	}
	return (0);
}

static void
wq_park_idle(struct darwin_wq *wq, struct darwin_wqthread *wt)
{

	if (wt->constrained) {
		wq->nconstrained--;
		wt->constrained = false;
	}
	if (wt->cooperative) {
		wq->ncoop[WQ_COOP_BUCKET(wt->qos)]--;
		wt->cooperative = false;
	}
	if (wt->manager) {
		wq->nmanager--;
		wt->manager = false;
	}
	wt->state = WQT_IDLE;
	TAILQ_INSERT_HEAD(&wq->idlelist, wt, idle);	/* LIFO, as xnu */
	wq->nidle++;
}

/*
 * A kevent or workloop request's kqueue wants a servicer: queue its
 * request (wq->mtx held).  Whether a worker should be made is returned.
 */
bool
wq_kqwl_redrive(struct darwin_wq *wq, struct darwin_kqwl *kqwl)
{
	struct darwin_wqreq *req = &kqwl->req;
	uint32_t pp;

	mtx_assert(&wq->mtx, MA_OWNED);
	if (!wq->exiting && kqwl_wants_thread(kqwl)) {
		req->kqwl = kqwl;
		req->count = 1;
		req->upcall = 0;
		if (kqwl->id == 0) {
			/* the workqueue kqueue: its events go to the manager */
			req->kind = WQR_KEVENT;
			req->manager = true;
			req->overcommit = false;
			req->qos = THREAD_QOS_UNSPECIFIED;
		} else {
			/* a workloop: at its thread request's QoS */
			pp = kqwl->treq != NULL ? (uint32_t)kqwl->treq->qos : 0;
			req->kind = WQR_WORKLOOP;
			req->manager = false;
			req->overcommit = true;	/* never held back */
			req->qos = wq_pp_qos(pp);
			if (req->qos == THREAD_QOS_UNSPECIFIED)
				req->qos = THREAD_QOS_LEGACY;
			if (pp & _PTHREAD_PRIORITY_OVERCOMMIT_FLAG)
				req->upcall = WQ_FLAG_THREAD_OVERCOMMIT;
		}
		wq_req_insert(wq, req);
		req->queued = true;
	}
	return (wq_dispatch(wq));
}

/* Hand out what may run now, making a worker if one is wanted. */
void
wq_kick(struct darwin_wq *wq)
{
	bool create;

	mtx_lock(&wq->mtx);
	create = wq_dispatch(wq);
	mtx_unlock(&wq->mtx);
	if (create)
		(void)wq_create_thread(wq);
}

/*
 * wt (curthread) stops servicing its kqueue (wq->mtx held, dropped
 * meanwhile): another servicer is asked for if events are left, and a
 * workloop with nothing left goes away.
 */
static void
wq_unbind(struct darwin_wq *wq, struct darwin_wqthread *wt)
{
	struct darwin_kqwl *kqwl = wt->kqwl;
	bool create;

	mtx_assert(&wq->mtx, MA_OWNED);
	wt->kqwl = NULL;
	wt->nevents = 0;
	kqwl->servicer = NULL;
	kqwl->refs++;
	create = wq_kqwl_redrive(wq, kqwl);
	mtx_unlock(&wq->mtx);
	kqwl_rele(curthread, kqwl);
	if (create)
		(void)wq_create_thread(wq);
	mtx_lock(&wq->mtx);
}

/*
 * wt (curthread), just given a kevent or workloop request, fetches the
 * kqueue's events for its upcall (wq->mtx held, dropped meanwhile).  With
 * none, it lets the kqueue go and takes the next request, or goes idle:
 * false then, to look again.
 */
static bool
wq_kevent_fetch(struct darwin_wq *wq, struct darwin_wqthread *wt)
{
	struct darwin_wqreq *req;
	int n;

	mtx_unlock(&wq->mtx);
	n = kqwl_upcall_events(curthread, wt, wt->kqwl);
	mtx_lock(&wq->mtx);
	if (n > 0) {
		wt->nevents = n;
		return (true);
	}
	wq_unbind(wq, wt);
	if ((req = wq_select_request(wq, wt)) != NULL)
		wq_bind(wq, wt, req);
	else
		wq_park_idle(wq, wt);
	return (false);
}

/*
 * The new worker's first code (fork callout, instead of fork_return):
 * park, then enter user space with its request, as xnu's
 * workq_unpark_continue.
 */
static void
wq_thread_start(void *arg, struct trapframe *frame)
{
	struct darwin_wqthread *wt = arg;
	struct darwin_wq *wq = wt->wq;
	bool create;

	mtx_lock(&wq->mtx);
	for (;;) {
		(void)wq_park(wq, wt, false);
		if (wt->state != WQT_RUN || wt->kqwl == NULL ||
		    wq_kevent_fetch(wq, wt))
			break;
	}
	create = wt->state == WQT_RUN && wq_dispatch(wq);
	wq_set_frame(wt, frame, wt->state == WQT_DIE);
	mtx_unlock(&wq->mtx);
	wq_thread_sigmask(false);
	if (create)
		(void)wq_create_thread(wq);
	fork_return(curthread, frame);
}

/* ---- making workers ---- */

struct wq_thread_init_args {
	struct darwin_wqthread *wt;
	uint32_t	tsd_offset;
};

/* thread_create() callback, before the worker runs. */
static int
wq_thread_init(struct thread *newtd, void *arg)
{
	struct wq_thread_init_args *ia = arg;
	struct darwin_wqthread *wt = ia->wt;
	struct darwin_wq *wq = wt->wq;
	int error;

	if ((error = mach_darwin_thread_port(newtd, &wt->kport)) != 0)
		return (error);
	wq_sigmask_user(&newtd->td_sigmask);	/* before it runs */
	wt->td = newtd;
	wt->tid = newtd->td_tid;
	if (ia->tsd_offset != 0)
		newtd->td_pcb->pcb_tpidrro_el0 = wt->stackaddr + PAGE_SIZE +
		    PTH_DEFAULT_STACKSIZE + PTHREAD_T_OFFSET + ia->tsd_offset;
	newtd->td_pcb->pcb_x[PCB_X19] = (uintptr_t)wq_thread_start;
	newtd->td_pcb->pcb_x[PCB_X20] = (uintptr_t)wt;

	mtx_lock(&wq->mtx);
	LIST_INSERT_HEAD(&wq->threads, wt, all);
	wq->nthreads++;
	wq_park_idle(wq, wt);
	(void)wq_dispatch(wq);
	mtx_unlock(&wq->mtx);
	return (0);
}

/*
 * Make an idle worker, from a thread of wq's process (curthread), with no
 * locks held.  Its stack, as xnu's workq_create_threadstack: guard page,
 * stack, pthread_t, below the process's thread stack hint.
 */
int
wq_create_thread(struct darwin_wq *wq)
{
	struct proc *p = wq->p;
	struct thread *td = curthread;
	struct wq_thread_init_args ia;
	struct darwin_wqthread *wt;
	vm_map_t map = &p->p_vmspace->vm_map;
	vm_offset_t addr;
	vm_size_t size;
	uint64_t wqthread;
	int pthsize, error;

	KASSERT(td->td_proc == p, ("wq_create_thread: not the process"));
	mtx_lock(&wq->mtx);
	if (wq->exiting || wq->nthreads + wq->ncreating >= (int)wq_max_threads) {
		mtx_unlock(&wq->mtx);
		return (EAGAIN);
	}
	wq->ncreating++;
	mtx_unlock(&wq->mtx);

	darwin_wq_params(p, &wqthread, &pthsize, &ia.tsd_offset);
	size = PAGE_SIZE + PTH_DEFAULT_STACKSIZE +
	    round_page(pthsize + PTHREAD_T_OFFSET);
	addr = 0;
	error = vm_map_find(map, NULL, 0, &addr, size, 0, VMFS_ANY_SPACE,
	    VM_PROT_RW, VM_PROT_ALL, 0) == KERN_SUCCESS ? 0 : ENOMEM;
	if (error == 0 && vm_map_protect(map, addr, addr + PAGE_SIZE,
	    VM_PROT_NONE, 0, VM_MAP_PROTECT_SET_PROT) != KERN_SUCCESS)
		error = ENOMEM;
	if (error == 0) {
		wt = malloc(sizeof(*wt), M_DARWIN_WQ, M_WAITOK | M_ZERO);
		wt->wq = wq;
		wt->stackaddr = addr;
		wt->first_use = true;
		ia.wt = wt;
		error = thread_create(td, NULL, wq_thread_init, &ia);
		if (error != 0) {
			if (wt->kport != 0)
				(void)mach_darwin_port_deallocate(wt->kport);
			free(wt, M_DARWIN_WQ);
		}
	}
	if (error != 0 && addr != 0)
		(void)vm_map_remove(map, addr, addr + size);
	mtx_lock(&wq->mtx);
	wq->ncreating--;
	mtx_unlock(&wq->mtx);
	return (error);
}

/* ---- syscalls ---- */

static struct darwin_wq *
wq_get(struct proc *p)
{

	return (darwin_proc_get_wq(p));
}

/* workq_open() (367) */
int
darwin_workq_open(struct thread *td, void *argp __unused)
{
	struct proc *p = td->td_proc;
	struct darwin_wq *wq;

	if (!darwin_wq_params(p, NULL, NULL, NULL))
		return (EINVAL);		/* not registered */
	if (wq_get(p) != NULL)
		return (0);
	wq = malloc(sizeof(*wq), M_DARWIN_WQ, M_WAITOK | M_ZERO);
	mtx_init(&wq->mtx, "darwin workq", NULL, MTX_DEF);
	wq->p = p;
	LIST_INIT(&wq->threads);
	TAILQ_INIT(&wq->idlelist);
	TAILQ_INIT(&wq->reqs);
	callout_init_mtx(&wq->timer, &wq->mtx, 0);
	sx_init(&wq->kq_sx, "darwin workq kqueues");
	if (!darwin_proc_set_wq(p, wq)) {
		callout_drain(&wq->timer);
		sx_destroy(&wq->kq_sx);
		mtx_destroy(&wq->mtx);
		free(wq, M_DARWIN_WQ);	/* another thread's came first */
	}
	td->td_retval[0] = 0;
	return (0);
}

static int
wq_reqthreads(struct thread *td, struct darwin_wq *wq, int reqcount,
    uint32_t pp, bool cooperative)
{
	struct darwin_wqreq *req, *nreq;
	int qos = wq_pp_qos(pp);
	bool overcommit = (pp & _PTHREAD_PRIORITY_OVERCOMMIT_FLAG) != 0;
	/*
	 * The event manager, as libpthread's kernel side served it before
	 * kevent workqueues (its own bucket, one thread at a time, ahead of
	 * the rest; the thread gets WQ_FLAG_THREAD_EVENT_MANAGER).  Today's
	 * xnu refuses a priority without a QoS here, but libdispatch built as
	 * Darling builds it (DISPATCH_USE_MGR_THREAD, no kevent workqueue)
	 * asks for its manager thread this way.
	 */
	bool manager = (pp & _PTHREAD_PRIORITY_EVENT_MANAGER_FLAG) != 0;
	bool create;

	if (manager) {
		qos = THREAD_QOS_UNSPECIFIED;
		overcommit = false;
	}
	if (wq == NULL || reqcount <= 0 || reqcount > UINT16_MAX ||
	    (qos == THREAD_QOS_UNSPECIFIED && !manager))
		return (EINVAL);
	if (cooperative) {
		/* as xnu: one at a time, never overcommit or the manager */
		if (manager || overcommit)
			return (EINVAL);
		if (reqcount > 1)
			return (ENOTSUP);
	}
	nreq = malloc(sizeof(*nreq), M_DARWIN_WQ, M_WAITOK | M_ZERO);
	mtx_lock(&wq->mtx);
	TAILQ_FOREACH(req, &wq->reqs, link)
		if (req->kind == WQR_THREADS && req->qos == qos &&
		    req->overcommit == overcommit && req->manager == manager &&
		    req->cooperative == cooperative)
			break;
	if (req != NULL)
		req->count += reqcount;
	else {
		req = nreq;
		nreq = NULL;
		req->kind = WQR_THREADS;
		req->qos = qos;
		req->overcommit = overcommit;
		req->cooperative = cooperative;
		req->manager = manager;
		req->count = reqcount;
		wq_req_insert(wq, req);
	}
	create = wq_dispatch(wq);
	mtx_unlock(&wq->mtx);
	free(nreq, M_DARWIN_WQ);
	/*
	 * Make workers while requests wait and none is idle: each new one
	 * takes a request that may run (wq_thread_init), and the last one
	 * made stays idle for the timer to wake.
	 */
	while (create && wq_create_thread(wq) == 0) {
		mtx_lock(&wq->mtx);
		create = !TAILQ_EMPTY(&wq->reqs) && wq->nidle == 0 &&
		    wq->nthreads + wq->ncreating < (int)wq_max_threads;
		mtx_unlock(&wq->mtx);
	}
	return (0);
}

/*
 * WQOPS_THREAD_RETURN (and a kevent or workloop servicer with nothing more
 * to do): the next request now, or park; either way back to user space at
 * wqthread (EJUSTRETURN: the frame is set).
 */
static int
wq_thread_return(struct thread *td, struct darwin_wq *wq)
{
	struct darwin_wqthread *wt;
	struct darwin_wqreq *req;
	bool create = false;
	int error;

	if (wq == NULL)
		return (EINVAL);
	mtx_lock(&wq->mtx);
	if ((wt = wq_find_thread(wq, td)) == NULL ||
	    (wt->state != WQT_RUN && !wt->restarting)) {
		mtx_unlock(&wq->mtx);
		return (EINVAL);
	}
	if (wt->restarting) {
		/* back after a stop (ERESTART): still parked, or given work */
		wt->restarting = false;
	} else {
		if (wt->kqwl != NULL)
			wq_unbind(wq, wt);
		if ((req = wq_select_request(wq, wt)) != NULL)
			wq_bind(wq, wt, req);
		else
			wq_park_idle(wq, wt);
	}
	for (;;) {
		if (wt->state == WQT_IDLE &&
		    (error = wq_park(wq, wt, true)) != 0) {
			wt->restarting = true;
			mtx_unlock(&wq->mtx);
			return (error);		/* ERESTART */
		}
		if (wt->state != WQT_RUN || wt->kqwl == NULL ||
		    wq_kevent_fetch(wq, wt))
			break;
	}
	if (wt->state == WQT_RUN)
		create = wq_dispatch(wq);
	wq_set_frame(wt, td->td_frame, wt->state == WQT_DIE);
	mtx_unlock(&wq->mtx);
	wq_thread_sigmask(false);		/* as xnu: reset it */
	if (create)
		(void)wq_create_thread(wq);
	return (EJUSTRETURN);
}

/*
 * WQOPS_THREAD_KEVENT_RETURN, WQOPS_THREAD_WORKLOOP_RETURN(changes,
 * nchanges): a servicer is done with its events.  Its changes are made, and
 * if events are pending it is handed them at once (xnu
 * workq_handle_stack_events); otherwise it returns as THREAD_RETURN.
 */
static int
wq_kevent_return(struct thread *td, struct darwin_wq *wq, int op,
    uint64_t changes, int nchanges)
{
	struct darwin_wqthread *wt;
	struct darwin_kqwl *kqwl;
	int error, n;

	if (wq == NULL)
		return (EINVAL);
	mtx_lock(&wq->mtx);
	if ((wt = wq_find_thread(wq, td)) == NULL) {
		mtx_unlock(&wq->mtx);
		return (EINVAL);
	}
	if (wt->restarting) {
		/* its changes were made before it parked */
		mtx_unlock(&wq->mtx);
		return (wq_thread_return(td, wq));
	}
	kqwl = wt->kqwl;
	if (wt->state != WQT_RUN || kqwl == NULL ||
	    (op == WQOPS_THREAD_WORKLOOP_RETURN) != (kqwl->id != 0)) {
		mtx_unlock(&wq->mtx);
		return (EINVAL);
	}
	mtx_unlock(&wq->mtx);
	error = kqwl_thread_return(td, kqwl, changes, nchanges, wt, &n);
	if (error != 0)
		return (error);
	if (n == 0)
		return (wq_thread_return(td, wq));
	mtx_lock(&wq->mtx);
	wt->nevents = n;
	wq_set_frame(wt, td->td_frame, false);
	mtx_unlock(&wq->mtx);
	wq_thread_sigmask(false);
	return (EJUSTRETURN);
}

/* workq_kernreturn(options, item, affinity, prio) (368) */
int
darwin_workq_kernreturn(struct thread *td, void *argp)
{
	register_t *a = argp;
	struct proc *p = td->td_proc;
	struct darwin_wq *wq = wq_get(p);
	struct darwin_wqthread *wt;
	struct workq_dispatch_config cfg;
	int options = (int)a[0], arg2 = (int)a[2], arg3 = (int)a[3];
	uint32_t pri;
	int error = 0, qos, relpri;

	if (!darwin_wq_params(p, NULL, NULL, NULL))
		return (EINVAL);
	td->td_retval[0] = 0;
	switch (options) {
	case WQOPS_QUEUE_NEWSPISUPP:
		if (wq != NULL) {
			mtx_lock(&wq->mtx);
			wq->serialno_offs = (uint64_t)arg2;
			mtx_unlock(&wq->mtx);
		}
		break;
	case WQOPS_QUEUE_REQTHREADS:
	case WQOPS_QUEUE_REQTHREADS2:
		error = wq_reqthreads(td, wq, arg2, (uint32_t)arg3,
		    options == WQOPS_QUEUE_REQTHREADS2);
		break;
	case WQOPS_SET_EVENT_MANAGER_PRIORITY:
		pri = (uint32_t)arg2;
		if (wq == NULL)
			return (EINVAL);
		if (pri & _PTHREAD_PRIORITY_SCHED_PRI_FLAG)
			pri &= _PTHREAD_PRIORITY_SCHED_PRI_MASK |
			    _PTHREAD_PRIORITY_SCHED_PRI_FLAG;
		else {
			qos = wq_pp_qos(pri);
			relpri = pp_relpri(pri);
			if (relpri > 0 || relpri < THREAD_QOS_MIN_TIER_IMPORTANCE ||
			    qos == THREAD_QOS_UNSPECIFIED)
				return (EINVAL);
			pri &= ~_PTHREAD_PRIORITY_FLAGS_MASK;
		}
		mtx_lock(&wq->mtx);
		if (wq->mgr_priority < pri)
			wq->mgr_priority = pri;
		mtx_unlock(&wq->mtx);
		break;
	case WQOPS_THREAD_RETURN:
		error = wq_thread_return(td, wq);
		break;
	case WQOPS_THREAD_KEVENT_RETURN:
	case WQOPS_THREAD_WORKLOOP_RETURN:
		error = wq_kevent_return(td, wq, options, (uint64_t)a[1], arg2);
		break;
	case WQOPS_SHOULD_NARROW:
		if (wq == NULL)
			return (EINVAL);
		mtx_lock(&wq->mtx);
		wt = wq_find_thread(wq, td);
		/* as xnu: any worker not overcommit (constrained, cooperative) */
		if (wt == NULL || wt->state != WQT_RUN ||
		    !(wt->constrained || wt->cooperative) ||
		    wq_pp_qos((uint32_t)arg2) == THREAD_QOS_UNSPECIFIED)
			error = EINVAL;
		else
			td->td_retval[0] =
			    wq_constrained_allowance(wq, wt) == 0;
		mtx_unlock(&wq->mtx);
		break;
	case WQOPS_SETUP_DISPATCH:
		memset(&cfg, 0, sizeof(cfg));
		error = copyin((void *)a[1], &cfg, MIN(sizeof(cfg),
		    (u_long)(u_int)arg2));
		if (error != 0)
			break;
		if ((cfg.wdc_flags & ~WORKQ_DISPATCH_SUPPORTED_FLAGS) != 0 ||
		    cfg.wdc_version < WORKQ_DISPATCH_MIN_SUPPORTED_VERSION) {
			error = ENOTSUP;
			break;
		}
		/* kept as xnu keeps them (for proc_info); nothing reads them */
		if (wq != NULL) {
			mtx_lock(&wq->mtx);
			wq->serialno_offs = cfg.wdc_queue_serialno_offs;
			if (cfg.wdc_version >= 2)
				wq->label_offs = cfg.wdc_queue_label_offs;
			mtx_unlock(&wq->mtx);
		}
		break;
	default:
		error = EINVAL;
		break;
	}
	return (error);
}

/* ---- the rest of darwin.ko ---- */

/* bsdthread_terminate: a worker leaves the pool. */
void
darwin_workq_thread_exit(struct thread *td)
{
	struct darwin_wq *wq = wq_get(td->td_proc);
	struct darwin_wqthread *wt;
	bool create = false;

	if (wq == NULL)
		return;
	mtx_lock(&wq->mtx);
	if ((wt = wq_find_thread(wq, td)) != NULL) {
		if (wt->kqwl != NULL)
			wq_unbind(wq, wt);	/* its kqueue wants another */
		LIST_REMOVE(wt, all);
		if (wt->state == WQT_IDLE) {
			TAILQ_REMOVE(&wq->idlelist, wt, idle);
			wq->nidle--;
		}
		if (wt->constrained)
			wq->nconstrained--;
		if (wt->cooperative)
			wq->ncoop[WQ_COOP_BUCKET(wt->qos)]--;
		if (wt->manager)
			wq->nmanager--;
		wq->nthreads--;
		free(wt, M_DARWIN_WQ);
		create = wq_dispatch(wq);
	}
	mtx_unlock(&wq->mtx);
	if (create)
		(void)wq_create_thread(wq);
}

/*
 * BSDTHREAD_CTL_WORKQ_ALLOW_KILL: a worker's pthread_kill permission.  Any
 * other thread gets 0 and nothing set, as xnu's workq_thread_allow_kill:
 * abort() calls it on whatever thread aborts, before the error path could
 * work (libSystem's cerror needs the pthread_t).
 */
int
darwin_workq_allow_kill(struct thread *td, int enable)
{
	struct darwin_wq *wq = wq_get(td->td_proc);
	struct darwin_wqthread *wt;

	if (wq == NULL)
		return (0);
	mtx_lock(&wq->mtx);
	if ((wt = wq_find_thread(wq, td)) != NULL)
		wt->allow_kill = enable != 0;
	mtx_unlock(&wq->mtx);
	return (0);
}

/* pthread_kill: a worker takes signals only if it allowed it (xnu). */
bool
darwin_workq_kill_denied(struct proc *p, lwpid_t tid)
{
	struct darwin_wq *wq = wq_get(p);
	struct darwin_wqthread *wt;
	bool denied = false;

	if (wq == NULL)
		return (false);
	mtx_lock(&wq->mtx);
	LIST_FOREACH(wt, &wq->threads, all)
		if (wt->tid == tid) {
			denied = !wt->allow_kill;
			break;
		}
	mtx_unlock(&wq->mtx);
	return (denied);
}

/*
 * compat.darwin.workq: written, a PID; read, that process's workqueue, for a
 * program that waits for work that doesn't run: its workers, the requests no
 * worker has, and the workloops with something to do or someone on them.
 * Root only.
 */
static int
darwin_workq_sysctl(SYSCTL_HANDLER_ARGS)
{
	static int pid;
	char buf[16] = "";
	struct darwin_kqwl *kqwl;
	struct darwin_wlknote *kn;
	struct darwin_wq *wq;
	struct darwin_wqthread *wt;
	struct darwin_wqreq *r;
	struct proc *p;
	struct sbuf *sb;
	u_long i;
	int error, n;

	if ((error = priv_check(req->td, PRIV_DRIVER)) != 0)
		return (error);
	if (req->newptr != NULL) {
		error = sysctl_handle_string(oidp, buf, sizeof(buf), req);
		if (error == 0)
			pid = (int)strtol(buf, NULL, 10);
		return (error);
	}
	if (pid <= 0)
		return (SYSCTL_OUT(req, "", 1));
	/* held and not locked: PGET_HOLD, which PGET_WANTREAD has */
	if (pget(pid, PGET_WANTREAD, &p) != 0)
		return (SYSCTL_OUT(req, "no such process",
		    sizeof("no such process")));
	if (!darwin_wq_params(p, NULL, NULL, NULL) ||
	    (wq = wq_get(p)) == NULL) {
		PRELE(p);
		return (SYSCTL_OUT(req, "no workqueue",
		    sizeof("no workqueue")));
	}
	/* no allocation under the mutex: what doesn't fit is cut off */
	sb = sbuf_new(NULL, NULL, 32768, SBUF_FIXEDLEN);
	mtx_lock(&wq->mtx);
	sbuf_printf(sb, "\n%d workers: %d idle, %d being made, %d constrained; "
	    "timer %s (%d us)", wq->nthreads, wq->nidle, wq->ncreating,
	    wq->nconstrained, callout_pending(&wq->timer) ? "set" : "off",
	    wq->timer_usecs);
	LIST_FOREACH(wt, &wq->threads, all)
		if (wt->state != WQT_IDLE)
			sbuf_printf(sb, "\n  worker %d: qos %d%s%s, workloop "
			    "%#jx", wt->tid, wt->qos,
			    wt->constrained ? " constrained" : "",
			    wt->state == WQT_DIE ? " dying" : "",
			    wt->kqwl != NULL ? (uintmax_t)wt->kqwl->id : 0);
	TAILQ_FOREACH(r, &wq->reqs, link)
		sbuf_printf(sb, "\n  WAITS for a worker: kind %d qos %d count "
		    "%u%s workloop %#jx", r->kind, r->qos, r->count,
		    r->overcommit ? " overcommit" : "",
		    r->kqwl != NULL ? (uintmax_t)r->kqwl->id : 0);
	for (i = 0; wq->wlhash != NULL && i <= wq->wlhashmask; i++)
		LIST_FOREACH(kqwl, &wq->wlhash[i], hash) {
			n = 0;
			LIST_FOREACH(kn, &kqwl->knotes, link)
				n++;
			if (!kqwl->treq_active && kqwl->kq->kq_count == 0 &&
			    kqwl->owner == 0 && kqwl->servicer == NULL &&
			    n == 0)
				continue;
			sbuf_printf(sb, "\n  workloop %#jx: owner %d, servicer "
			    "%d, request %s, %d events, %d waiters%s",
			    (uintmax_t)kqwl->id, kqwl->owner,
			    kqwl->servicer != NULL ? kqwl->servicer->tid : 0,
			    kqwl->treq_active ? "active" : kqwl->treq != NULL ?
			    "taken" : "none", kqwl->kq->kq_count, n,
			    kqwl->req.queued ? ", queued" : "");
		}
	mtx_unlock(&wq->mtx);
	PRELE(p);
	(void)sbuf_finish(sb);
	error = SYSCTL_OUT(req, sbuf_data(sb), sbuf_len(sb) + 1);
	sbuf_delete(sb);
	return (error);
}

SYSCTL_DECL(_compat_darwin);
SYSCTL_PROC(_compat_darwin, OID_AUTO, workq,
    CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_MPSAFE, NULL, 0,
    darwin_workq_sysctl, "A",
    "A process's workers, and the work that waits for one (write its PID)");

/* Process exit or exec: its threads are gone. */
void
darwin_workq_free(void *arg)
{
	struct darwin_wq *wq = arg;
	struct darwin_wqthread *wt;
	struct darwin_wqreq *req;

	if (wq == NULL)
		return;
	mtx_lock(&wq->mtx);
	wq->exiting = true;
	mtx_unlock(&wq->mtx);
	callout_drain(&wq->timer);
	/* its kqueues first: before exit frees the descriptor table */
	kqwl_free_all(curthread, wq);
	while ((wt = LIST_FIRST(&wq->threads)) != NULL) {
		LIST_REMOVE(wt, all);
		free(wt, M_DARWIN_WQ);
	}
	while ((req = TAILQ_FIRST(&wq->reqs)) != NULL) {
		TAILQ_REMOVE(&wq->reqs, req, link);
		if (req->kind == WQR_THREADS)
			free(req, M_DARWIN_WQ);
	}
	sx_destroy(&wq->kq_sx);
	mtx_destroy(&wq->mtx);
	free(wq, M_DARWIN_WQ);
}
