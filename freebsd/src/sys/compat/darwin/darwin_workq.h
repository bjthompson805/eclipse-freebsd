/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * What darwin.ko's workqueue (darwin_workq.c) and its kevent workqueue and
 * workloops (darwin_kqwl.c) share.  Locks, in the order taken: a
 * workloop's sx, a kqueue's lock, the workqueue's mutex.
 */

#ifndef _COMPAT_DARWIN_DARWIN_WORKQ_H_
#define	_COMPAT_DARWIN_DARWIN_WORKQ_H_

MALLOC_DECLARE(M_DARWIN_WQ);

/* bsd/pthread/workqueue_syscalls.h */
#define	WQ_FLAG_THREAD_PRIO_QOS		0x00004000
#define	WQ_FLAG_THREAD_OVERCOMMIT	0x00010000
#define	WQ_FLAG_THREAD_REUSE		0x00020000
#define	WQ_FLAG_THREAD_NEWSPI		0x00040000
#define	WQ_FLAG_THREAD_KEVENT		0x00080000
#define	WQ_FLAG_THREAD_EVENT_MANAGER	0x00100000
#define	WQ_FLAG_THREAD_TSD_BASE_SET	0x00200000
#define	WQ_FLAG_THREAD_WORKLOOP		0x00400000
#define	WQ_FLAG_THREAD_COOPERATIVE	0x01000000
#define	WQ_KEVENT_LIST_LEN		16
#define	WQ_KEVENT_DATA_SIZE		(32 * 1024)

/* the worker's stack (xnu workq_create_threadstack, arm64) */
#define	PTH_DEFAULT_STACKSIZE		(512 * 1024)
#define	PTHREAD_T_OFFSET		(12 * 1024)

/* osfmk/mach/thread_policy.h */
#define	THREAD_QOS_UNSPECIFIED		0
#define	THREAD_QOS_MAINTENANCE		1
#define	THREAD_QOS_LEGACY		4
#define	THREAD_QOS_USER_INTERACTIVE	6

/* xnu's cooperative pool buckets (_wq_bucket): MT and BG share one */
#define	WQ_COOP_BUCKETS			5
#define	WQ_COOP_BUCKET(qos)		((qos) == THREAD_QOS_MAINTENANCE ? 0 : \
					    (qos) - 2)

enum wqt_state { WQT_IDLE, WQT_RUN, WQT_DIE };

/* what a request asks for: plain workers, or a kevent or workloop servicer */
enum wqr_kind { WQR_THREADS, WQR_KEVENT, WQR_WORKLOOP };

struct darwin_wq;
struct darwin_kqwl;

struct darwin_wqthread {
	LIST_ENTRY(darwin_wqthread) all;
	TAILQ_ENTRY(darwin_wqthread) idle;
	struct darwin_wq *wq;
	struct thread	*td;
	lwpid_t		tid;
	uint64_t	stackaddr;	/* base of guard + stack + pthread_t */
	mach_port_name_t kport;
	enum wqt_state	state;
	bool		first_use;
	bool		constrained;	/* runs a constrained request */
	bool		cooperative;	/* runs a cooperative pool request */
	bool		manager;	/* runs the event manager request */
	bool		allow_kill;	/* BSDTHREAD_CTL_WORKQ_ALLOW_KILL */
	bool		restarting;	/* THREAD_RETURN left with ERESTART */
	int		qos;
	uint32_t	upcall_flags;	/* of the request it runs */
	struct darwin_kqwl *kqwl;	/* the kqueue it services, if any */
	int		nevents;	/* events it was handed (kqwl) */
};

struct darwin_wqreq {
	TAILQ_ENTRY(darwin_wqreq) link;
	enum wqr_kind	kind;
	int		qos;
	bool		overcommit;	/* runs regardless of the constraint */
	bool		cooperative;	/* the cooperative pool's (REQTHREADS2) */
	bool		manager;	/* the event manager (first, alone) */
	bool		queued;		/* (kqwl's own) on the list */
	uint32_t	count;
	uint32_t	upcall;		/* extra upcall flags (kqwl's) */
	struct darwin_kqwl *kqwl;	/* WQR_KEVENT, WQR_WORKLOOP */
};

struct darwin_wq {
	struct mtx	mtx;
	struct proc	*p;
	LIST_HEAD(, darwin_wqthread) threads;
	TAILQ_HEAD(, darwin_wqthread) idlelist;
	TAILQ_HEAD(, darwin_wqreq) reqs;	/* QoS high first */
	int		nthreads;
	int		nidle;
	int		nconstrained;		/* running constrained requests */
	int		ncoop[WQ_COOP_BUCKETS];	/* running cooperative, by bucket */
	int		nmanager;		/* running the event manager */
	int		ncreating;
	uint64_t	serialno_offs;
	uint64_t	label_offs;
	uint32_t	mgr_priority;
	struct callout	timer;
	int		timer_usecs;
	bool		exiting;
	/* darwin_kqwl.c */
	bool		kevent_mode;	/* keep an idle worker for events */
	struct sx	kq_sx;		/* makes kqueues */
	struct file	*mon_fp;	/* where EVFILT_DARWINKQ knotes live */
	struct darwin_kqwl *attaching;	/* the one being watched now */
	struct darwin_kqwl *wqkq;	/* the workqueue kqueue */
	LIST_HEAD(darwin_kqwl_head, darwin_kqwl) *wlhash; /* workloops */
	u_long		wlhashmask;
};

/* A NOTE_WL_* knote of a workloop (xnu's are kernel knotes). */
struct darwin_wlknote {
	LIST_ENTRY(darwin_wlknote) link;
	uint64_t	ident;
	uint16_t	flags;
	uint32_t	sfflags;
	int32_t		qos;
	uint64_t	udata;
	uint64_t	ext[4];
	struct thread	*waiter;	/* in NOTE_WL_SYNC_WAIT */
	bool		dropped;	/* deleted under its waiter */
};

/* The workqueue kqueue (id 0) or a workloop. */
struct darwin_kqwl {
	LIST_ENTRY(darwin_kqwl) hash;
	struct darwin_wq *wq;
	uint64_t	id;
	struct file	*fp;		/* its kqueue */
	struct kqueue	*kq;
	struct sx	sx;		/* EVFILT_WORKLOOP changes (filt_wllock) */
	/* under wq->mtx (the knotes also under sx to change) */
	u_int		refs;
	u_int		gen;		/* lookups */
	bool		dead;
	struct darwin_wqreq req;	/* its thread request */
	struct darwin_wqthread *servicer;
	lwpid_t		owner;		/* NOTE_WL_DISCOVER_OWNER's */
	struct darwin_wlknote *treq;	/* NOTE_WL_THREAD_REQUEST */
	bool		treq_active;
	LIST_HEAD(, darwin_wlknote) knotes;	/* the others */
	/*
	 * kqueue_workloop_ctl's KQ_WORKLOOP_CREATE flags: made up front,
	 * held (one reference) until KQ_WORKLOOP_DESTROY (released).
	 */
	int		params;
	bool		params_released;
};

/* darwin_workq.c */
int	wq_pp_qos(uint32_t pp);
bool	wq_kqwl_redrive(struct darwin_wq *wq, struct darwin_kqwl *kqwl);
void	wq_kick(struct darwin_wq *wq);
int	wq_create_thread(struct darwin_wq *wq);
uint64_t wq_kevent_list(struct darwin_wqthread *wt);

/* darwin_kqwl.c */
bool	kqwl_wants_thread(struct darwin_kqwl *kqwl);
int	kqwl_upcall_events(struct thread *td, struct darwin_wqthread *wt,
	    struct darwin_kqwl *kqwl);
int	kqwl_thread_return(struct thread *td, struct darwin_kqwl *kqwl,
	    uint64_t changes, int nchanges, struct darwin_wqthread *wt,
	    int *np);
void	kqwl_rele(struct thread *td, struct darwin_kqwl *kqwl);
void	kqwl_free_all(struct thread *td, struct darwin_wq *wq);

#endif /* !_COMPAT_DARWIN_DARWIN_WORKQ_H_ */
