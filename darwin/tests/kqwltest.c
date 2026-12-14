/*
 * kqwltest: darwin.ko's kevent workqueue and workloops (darwin_kqwl.c),
 * driven as Apple's libdispatch drives them, through libpthread's private
 * setup (_pthread_workqueue_init_with_workloop) and kevent_qos/kevent_id.
 * Nothing here may use libdispatch: the workqueue is set up once, by us.
 * Needs a kernel with the EVFILT_DARWINKQ slot.  Build: sh semtest.sh
 * kqwltest.
 */
#include <errno.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

struct kevq {				/* kevent_qos_s */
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

int kevent_qos(int, const struct kevq *, int, struct kevq *, int, void *,
    size_t *, unsigned int);
int kevent_id(uint64_t, const struct kevq *, int, struct kevq *, int, void *,
    size_t *, unsigned int);
typedef void (*wq_fn)(unsigned long);
typedef void (*kev_fn)(void **, int *);
typedef void (*wl_fn)(uint64_t *, void **, int *);
int _pthread_workqueue_init_with_workloop(wq_fn, kev_fn, wl_fn, int, int);
int _pthread_workqueue_supported(void);
int __kqueue_workloop_ctl(uintptr_t, uint64_t, void *, size_t);

#define	EVFILT_USER_D		(-10)
#define	EVFILT_WORKLOOP		(-17)
#define	D_EV_ADD		0x0001
#define	D_EV_DELETE		0x0002
#define	D_EV_ENABLE		0x0004
#define	D_EV_DISABLE		0x0008
#define	D_EV_CLEAR		0x0020
#define	D_EV_ERROR		0x4000
#define	D_NOTE_TRIGGER		0x01000000
#define	KF_IMMEDIATE		0x000001
#define	KF_ERROR_EVENTS		0x000002
#define	KF_WORKQ		0x000020
#define	KF_WORKLOOP		0x000400
#define	KF_MUST_EXIST		0x020000
#define	NOTE_WL_THREAD_REQUEST	0x00000001
#define	NOTE_WL_SYNC_WAIT	0x00000004
#define	NOTE_WL_SYNC_WAKE	0x00000008
#define	NOTE_WL_END_OWNERSHIP	0x00000020
#define	NOTE_WL_DISCOVER_OWNER	0x00000080
#define	NOTE_WL_IGNORE_ESTALE	0x00000100
#define	WL_ADDR			1
#define	WL_MASK			2
#define	WL_VALUE		3
#define	WORKQ_FEATURE_KEVENT	0x40
#define	WORKQ_FEATURE_WORKLOOP	0x80
#define	PP_MANAGER		0x02000000
#define	PP_UTILITY		0x000004ff	/* QoS utility, relpri 0 */

#define	CALLS	"(kevent %d, workloop %d)"

static int pass, fail;

static void
check(int ok, const char *what)
{
	printf("%s: %s\n", ok ? "ok" : "FAIL", what);
	if (ok)
		pass++;
	else
		fail++;
}

/* ---- the callbacks: count, keep the events, maybe delete the request ---- */

static _Atomic int kev_calls, wl_calls, delete_treq = 1;
static _Atomic uint64_t wl_seen[64];
static struct kevq last_kev, last_wl;
static _Atomic uint64_t last_wl_id;

static void
worker_cb(unsigned long pp)
{
	(void)pp;
}

static void
kevent_cb(void **events, int *nevents)
{
	if (*nevents > 0)
		memcpy(&last_kev, *events, sizeof(last_kev));
	*nevents = 0;
	kev_calls++;
}

/*
 * A Mach receive knote on a workloop, as an XPC listener's (EV_DISPATCH):
 * each event takes one message off the port and re-enables the knote.
 */
#define	EVFILT_MACHPORT_D	(-8)
#define	D_EV_DISPATCH		0x0080
static _Atomic int mp_calls, mp_msgs;

static void
machport_event(struct kevq *ev, struct kevq *change)
{
	struct {
		mach_msg_header_t h;
		char body[64];
		mach_msg_trailer_t t;
	} m;

	memset(&m, 0, sizeof(m));
	if (mach_msg(&m.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(m),
	    (mach_port_t)ev->ident, 0, MACH_PORT_NULL) == MACH_MSG_SUCCESS)
		mp_msgs++;
	*change = *ev;
	change->flags = D_EV_ENABLE;
	mp_calls++;
}

static void
workloop_cb(uint64_t *id, void **events, int *nevents)
{
	struct kevq *ev = *events;
	int i, n = *nevents, out = 0;

	for (i = 0; i < n; i++)
		if (ev[i].filter == EVFILT_MACHPORT_D) {
			struct kevq c;

			machport_event(&ev[i], &c);
			ev[0] = c;
			*nevents = 1;
			wl_calls++;
			return;
		}
	if (n > 0)
		memcpy(&last_wl, ev, sizeof(last_wl));
	last_wl_id = *id;
	for (i = 0; i < 64; i++) {
		uint64_t z = 0;
		if (atomic_compare_exchange_strong(&wl_seen[i], &z, *id))
			break;
	}
	/* as libdispatch's DISPATCH_WORKLOOP_ASYNC_LEAVE: drop the request */
	for (i = 0; delete_treq && i < n; i++) {
		if (ev[i].filter == EVFILT_WORKLOOP &&
		    (ev[i].fflags & NOTE_WL_THREAD_REQUEST)) {
			struct kevq d = {
				.ident = *id, .filter = EVFILT_WORKLOOP,
				.flags = D_EV_ADD | D_EV_DELETE | D_EV_ENABLE,
				.fflags = NOTE_WL_THREAD_REQUEST, .udata = *id,
			};
			ev[out++] = d;
			break;
		}
	}
	*nevents = out;
	wl_calls++;
}

/* Wait (2 s at most) for *counter to reach want. */
static int
wait_for(_Atomic int *counter, int want)
{
	int i;

	for (i = 0; i < 2000 && *counter < want; i++)
		usleep(1000);
	return (*counter >= want);
}

static struct kevq
treq(uint64_t id, uint32_t pp, uint32_t fflags, uint16_t flags)
{
	struct kevq k = {
		.ident = id, .filter = EVFILT_WORKLOOP, .flags = flags,
		.fflags = NOTE_WL_THREAD_REQUEST | fflags, .qos = (int32_t)pp,
		.udata = id,
	};
	return (k);
}

/* kevent_id with ERROR_EVENTS: 0, or the first change error. */
static int
wl_change(uint64_t id, struct kevq *ch, int n, unsigned flags)
{
	struct kevq out[4];
	int r;

	r = kevent_id(id, ch, n, out, 4, NULL, NULL,
	    KF_WORKLOOP | KF_IMMEDIATE | KF_ERROR_EVENTS | flags);
	if (r < 0)
		return (-errno);
	return (r == 0 ? 0 : (out[0].flags & D_EV_ERROR) ? (int)out[0].data :
	    -1000);
}

static int
wl_exists(uint64_t id)
{
	int r = kevent_id(id, NULL, 0, NULL, 0, NULL, NULL,
	    KF_WORKLOOP | KF_IMMEDIATE | KF_ERROR_EVENTS | KF_MUST_EXIST);

	return (r == 0 ? 1 : errno == ENOENT ? 0 : -errno);
}

/* ---- sync waiter ---- */

static uint64_t sync_id;
static _Atomic int waiter_ready, waiter_done, waiter_rc = -1;
static _Atomic mach_port_t waiter_port;

static void *
waiter(void *arg)
{
	struct kevq w = { .filter = EVFILT_WORKLOOP,
	    .flags = D_EV_ADD | D_EV_DISABLE, .fflags = NOTE_WL_SYNC_WAIT,
	    .qos = PP_UTILITY };

	(void)arg;
	w.ident = pthread_mach_thread_np(pthread_self());
	waiter_port = (mach_port_t)w.ident;
	waiter_ready = 1;
	waiter_rc = wl_change(sync_id, &w, 1, 0);
	waiter_done = 1;
	return (NULL);
}

int
main(void)
{
	struct kevq k, out[4];
	uint64_t word;
	pthread_t th;
	int feat, r, c, i;
	mach_port_t self = pthread_mach_thread_np(pthread_self());

	feat = _pthread_workqueue_supported();
	check((feat & (WORKQ_FEATURE_KEVENT | WORKQ_FEATURE_WORKLOOP)) ==
	    (WORKQ_FEATURE_KEVENT | WORKQ_FEATURE_WORKLOOP),
	    "workqueue reports KEVENT and WORKLOOP");
	if ((feat & WORKQ_FEATURE_WORKLOOP) == 0) {
		printf("kqwltest: %d/%d passed (kernel without the filter "
		    "slot?)\n", pass, pass + fail);
		return (1);
	}
	r = _pthread_workqueue_init_with_workloop(worker_cb, kevent_cb,
	    workloop_cb, 0, 0);
	check(r == 0, "workqueue set up with kevent and workloop callbacks");

	/* -- the workqueue kqueue: the manager's EVFILT_USER -- */
	k = (struct kevq){ .ident = 1, .filter = EVFILT_USER_D,
	    .flags = D_EV_ADD | D_EV_CLEAR, .qos = PP_MANAGER };
	r = kevent_qos(-1, &k, 1, NULL, 0, NULL, NULL, KF_WORKQ | KF_IMMEDIATE);
	check(r == 0, "KEVENT_FLAG_WORKQ registers the manager knote");
	k = (struct kevq){ .ident = 1, .filter = EVFILT_USER_D,
	    .fflags = D_NOTE_TRIGGER };
	r = kevent_qos(-1, &k, 1, out, 1, NULL, NULL,
	    KF_WORKQ | KF_IMMEDIATE | KF_ERROR_EVENTS);
	check(r == 0 && wait_for(&kev_calls, 1) && last_kev.ident == 1 &&
	    last_kev.filter == EVFILT_USER_D,
	    "a trigger brings a kevent thread with the event");
	r = kevent_qos(-1, &k, 1, out, 1, NULL, NULL,
	    KF_WORKQ | KF_IMMEDIATE | KF_ERROR_EVENTS);
	check(r == 0 && wait_for(&kev_calls, 2), "and again after it parked");

	/* -- a thread request brings a servicer, which drops it -- */
	k = treq(0x1000, PP_UTILITY, 0, D_EV_ADD | D_EV_ENABLE);
	c = wl_calls;
	r = wl_change(0x1000, &k, 1, 0);
	check(r == 0 && wait_for(&wl_calls, c + 1) && last_wl_id == 0x1000 &&
	    last_wl.filter == EVFILT_WORKLOOP &&
	    (last_wl.fflags & NOTE_WL_THREAD_REQUEST) &&
	    last_wl.udata == 0x1000,
	    "NOTE_WL_THREAD_REQUEST: a servicer with the workloop's id");
	usleep(20000);
	check(wl_exists(0x1000) == 0,
	    "the dropped request's workloop is gone (MUST_EXIST: ENOENT)");

	/* -- errors -- */
	k = treq(0x2000, 0, 0, D_EV_ADD | D_EV_ENABLE);
	check(wl_change(0x2000, &k, 1, 0) == ERANGE, "no QoS: ERANGE");
	k = treq(0x2001, PP_UTILITY, 0, D_EV_ADD | D_EV_ENABLE);
	check(wl_change(0x2000, &k, 1, 0) == EINVAL,
	    "a request for another id: EINVAL");
	k = treq(0x2000, PP_UTILITY, 0, D_EV_DELETE);
	check(wl_change(0x2000, &k, 1, 0) == ENOENT, "EV_DELETE of none: ENOENT");
	k = treq(0x2000, PP_UTILITY, 0, D_EV_ADD | D_EV_DELETE | D_EV_ENABLE);
	check(wl_change(0x2000, &k, 1, 0) == 0,
	    "EV_ADD|EV_DELETE of none: no error");
	usleep(5000);
	check(wl_exists(0x2000) == 0, "and the workloop doesn't stay");

	/* -- the debounce -- */
	word = 5;
	k = treq(0x3000, PP_UTILITY, 0, D_EV_ADD | D_EV_ENABLE);
	k.ext[WL_ADDR] = (uint64_t)&word;
	k.ext[WL_MASK] = 0xff;
	k.ext[WL_VALUE] = 6;
	check(wl_change(0x3000, &k, 1, 0) == ESTALE, "a stale value: ESTALE");
	k.fflags |= NOTE_WL_IGNORE_ESTALE;
	c = wl_calls;
	r = wl_change(0x3000, &k, 1, 0);
	usleep(100000);
	check(r == 0 && wl_calls == c,
	    "NOTE_WL_IGNORE_ESTALE: no error, no request");
	k.ext[WL_VALUE] = 0x105;		/* same under the mask */
	r = wl_change(0x3000, &k, 1, 0);
	check(r == 0 && wait_for(&wl_calls, c + 1) && last_wl_id == 0x3000 &&
	    last_wl.ext[WL_VALUE] == 5,
	    "a current value: the request, with the word read");

	/* -- ownership: no servicer while the owner drains -- */
	word = (uint64_t)self | 0x3;
	k = treq(0x4000, PP_UTILITY, NOTE_WL_DISCOVER_OWNER,
	    D_EV_ADD | D_EV_ENABLE);
	k.ext[WL_ADDR] = (uint64_t)&word;
	k.ext[WL_MASK] = 0;
	c = wl_calls;
	r = wl_change(0x4000, &k, 1, 0);
	usleep(100000);
	check(r == 0 && wl_calls == c,
	    "NOTE_WL_DISCOVER_OWNER: owned by us, no servicer");
	k = treq(0x4000, PP_UTILITY, NOTE_WL_END_OWNERSHIP,
	    D_EV_ADD | D_EV_ENABLE);
	r = wl_change(0x4000, &k, 1, 0);
	check(r == 0 && wait_for(&wl_calls, c + 1) && last_wl_id == 0x4000,
	    "NOTE_WL_END_OWNERSHIP: then the servicer comes");
	word = 0x7fffff00;			/* no such port */
	k = treq(0x4001, PP_UTILITY, NOTE_WL_DISCOVER_OWNER,
	    D_EV_ADD | D_EV_ENABLE);
	k.ext[WL_ADDR] = (uint64_t)&word;
	check(wl_change(0x4001, &k, 1, 0) == EOWNERDEAD,
	    "an owner that isn't a thread: EOWNERDEAD");

	/* -- synchronous waiters -- */
	sync_id = 0x5000;
	pthread_create(&th, NULL, waiter, NULL);
	while (!waiter_ready)
		usleep(1000);
	usleep(100000);
	check(!waiter_done, "NOTE_WL_SYNC_WAIT blocks");
	k = (struct kevq){ .ident = waiter_port, .filter = EVFILT_WORKLOOP,
	    .flags = D_EV_ADD | D_EV_DISABLE, .fflags = NOTE_WL_SYNC_WAKE };
	r = wl_change(0x5000, &k, 1, 0);
	wait_for(&waiter_done, 1);
	check(r == 0 && waiter_done && waiter_rc == 0,
	    "NOTE_WL_SYNC_WAKE wakes it");
	pthread_join(th, NULL);
	k.flags = D_EV_DELETE | D_EV_ENABLE;
	k.fflags = NOTE_WL_SYNC_WAKE | NOTE_WL_END_OWNERSHIP;
	check(wl_change(0x5000, &k, 1, 0) == 0, "SYNC_END deletes the knote");
	check(wl_change(0x5000, &k, 1, 0) == ENOENT, "a second one: ENOENT");
	check(wl_exists(0x5000) == 0, "and the workloop is gone");

	k = (struct kevq){ .ident = self, .filter = EVFILT_WORKLOOP,
	    .flags = D_EV_ADD | D_EV_DISABLE, .fflags = NOTE_WL_SYNC_WAKE };
	r = wl_change(0x5001, &k, 1, 0);
	k.fflags = NOTE_WL_SYNC_WAIT;
	check(r == 0 && wl_change(0x5001, &k, 1, 0) == 0,
	    "a WAKE posted first: the WAIT returns at once");
	k.flags = D_EV_DELETE | D_EV_ENABLE;
	k.fflags = NOTE_WL_SYNC_WAKE | NOTE_WL_END_OWNERSHIP;
	check(wl_change(0x5001, &k, 1, 0) == 0 && wl_exists(0x5001) == 0,
	    "deleted, the workloop goes");
	k = (struct kevq){ .ident = self, .filter = EVFILT_WORKLOOP,
	    .flags = D_EV_ADD | D_EV_DISABLE, .fflags = NOTE_WL_SYNC_WAIT };
	r = kevent_id(0x5002, &k, 1, out, 1, NULL, NULL,
	    KF_WORKLOOP | KF_IMMEDIATE);
	check(r == 1 && (out[0].flags & D_EV_ERROR) && out[0].data == ENOTSUP,
	    "a wait without ERROR_EVENTS: ENOTSUP");
	k.flags = D_EV_DELETE | D_EV_ENABLE;
	k.fflags = NOTE_WL_SYNC_WAKE | NOTE_WL_END_OWNERSHIP;
	(void)wl_change(0x5002, &k, 1, 0);

	/* -- another filter's events on a workloop bring its servicer -- */
	delete_treq = 0;
	k = (struct kevq){ .ident = 7, .filter = EVFILT_USER_D,
	    .flags = D_EV_ADD | D_EV_CLEAR, .udata = 0x77 };
	check(wl_change(0x6000, &k, 1, 0) == 0, "EVFILT_USER on a workloop");
	c = wl_calls;
	/* a touch sets udata (xnu and FreeBSD): pass it, as libdispatch does */
	k = (struct kevq){ .ident = 7, .filter = EVFILT_USER_D,
	    .fflags = D_NOTE_TRIGGER, .udata = 0x77 };
	r = wl_change(0x6000, &k, 1, 0);
	check(r == 0 && wait_for(&wl_calls, c + 1) && last_wl_id == 0x6000 &&
	    last_wl.filter == EVFILT_USER_D && last_wl.ident == 7 &&
	    last_wl.udata == 0x77, "its trigger brings the servicer");
	usleep(20000);
	check(wl_exists(0x6000) == 1, "the knote keeps the workloop");
	k.flags = D_EV_DELETE;
	k.fflags = 0;
	check(wl_change(0x6000, &k, 1, 0) == 0 && wl_exists(0x6000) == 0,
	    "deleting it lets the workloop go");
	delete_treq = 1;

	/* -- many at once -- */
	memset(wl_seen, 0, sizeof(wl_seen));
	c = wl_calls;
	for (i = 0; i < 32; i++) {
		k = treq(0x10000 + i * 16, PP_UTILITY, 0, D_EV_ADD | D_EV_ENABLE);
		(void)wl_change(k.ident, &k, 1, 0);
	}
	wait_for(&wl_calls, c + 32);
	usleep(20000);
	for (r = 0, i = 0; i < 32; i++)
		r += wl_exists(0x10000 + i * 16) != 0;
	check(wl_calls == c + 32 && r == 0,
	    "32 workloops at once: 32 servicers, all gone after");

	/*
	 * -- a burst of messages on a workloop's Mach receive knote
	 * (EV_DISPATCH, re-enabled after each), as an XPC peer sees a burst
	 * of events: every message gets its own servicer call --
	 */
	{
		mach_port_t p;
		struct {
			mach_msg_header_t h;
			char body[16];
		} s;
		struct kevq k;

		mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
		    &p);
		mach_port_insert_right(mach_task_self(), p, p,
		    MACH_MSG_TYPE_MAKE_SEND);
		for (i = 0; i < 5; i++) {
			memset(&s, 0, sizeof(s));
			s.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
			s.h.msgh_size = sizeof(s);
			s.h.msgh_remote_port = p;
			s.h.msgh_id = 100 + i;
			mach_msg(&s.h, MACH_SEND_MSG | MACH_SEND_TIMEOUT,
			    sizeof(s), 0, MACH_PORT_NULL, 0, MACH_PORT_NULL);
		}
		mp_calls = mp_msgs = 0;
		k = (struct kevq){ .ident = p, .filter = EVFILT_MACHPORT_D,
		    .flags = D_EV_ADD | D_EV_ENABLE | D_EV_DISPATCH,
		    .udata = 0x8100 };
		r = wl_change(0x8100, &k, 1, 0);
		wait_for(&mp_msgs, 5);
		check(r == 0 && mp_msgs == 5,
		    "5 messages queued on a workloop's receive knote: all 5 "
		    "taken, one servicer call each (EV_DISPATCH, re-enabled)");
		printf("  (%d calls, %d messages)\n", (int)mp_calls,
		    (int)mp_msgs);
		/* and one sent while the knote is enabled and idle */
		s.h.msgh_id = 200;
		mach_msg(&s.h, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof(s), 0,
		    MACH_PORT_NULL, 0, MACH_PORT_NULL);
		check(wait_for(&mp_msgs, 6), "a later message wakes it again");
		k.flags = D_EV_DELETE;
		(void)wl_change(0x8100, &k, 1, 0);
		mach_port_mod_refs(mach_task_self(), p, MACH_PORT_RIGHT_RECEIVE,
		    -1);
		mach_port_deallocate(mach_task_self(), p);
	}

	/* -- kqueue_workloop_ctl: a workloop made up front, held -- */
	{
		struct {
			int32_t version, flags;
			uint64_t id;
			int32_t pri, pol, cpu, refill;
			uint32_t wiport;
		} __attribute__((packed)) wp = { sizeof(wp),
		    0x01 /* KQ_WORKLOOP_CREATE_SCHED_PRI */, 0x7000, 47 };

		check(__kqueue_workloop_ctl(1, 0, &wp, sizeof(wp)) == 0 &&
		    wl_exists(0x7000) == 1,
		    "workloop_ctl CREATE: the workloop is there, idle");
		check(__kqueue_workloop_ctl(1, 0, &wp, sizeof(wp)) == -1 &&
		    errno == EEXIST, "CREATE again: EEXIST");
		usleep(20000);
		check(wl_exists(0x7000) == 1, "held while nothing is on it");
		check(__kqueue_workloop_ctl(2, 0, &wp, sizeof(wp)) == 0 &&
		    wl_exists(0x7000) == 0, "DESTROY: it goes");
		check(__kqueue_workloop_ctl(2, 0, &wp, sizeof(wp)) == -1 &&
		    errno == ENOENT, "DESTROY again: ENOENT");
		wp.id = 0x7001;
		wp.flags = 0;
		check(__kqueue_workloop_ctl(1, 0, &wp, sizeof(wp)) == -1 &&
		    errno == EINVAL, "CREATE with no attributes: EINVAL");
		wp.flags = 0x01;
		check(__kqueue_workloop_ctl(1, 0, &wp, sizeof(wp) - 4) == -1 &&
		    errno == EINVAL, "a size not the version: EINVAL");
	}

	printf("calls " CALLS "\n", (int)kev_calls, (int)wl_calls);
	printf("kqwltest: %d/%d passed\n", pass, pass + fail);
	return (fail != 0);
}
