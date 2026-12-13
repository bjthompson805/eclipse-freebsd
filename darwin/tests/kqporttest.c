/*
 * kqporttest: EVFILT_MACHPORT on a receive right (not a port set), as
 * xnu: activation by a queued message, the port's name without
 * MACH_RCV_MSG, direct receive into the knote's own buffer or into
 * kevent_qos's data_out buffer, MACH_RCV_TOO_LARGE with the port's name,
 * a message queued before the knote, EV_EOF when the right dies, and a
 * libdispatch MACH_RECV source (what every XPC listener, trustd's
 * included, sits on).
 */
#include <dispatch/dispatch.h>
#include <errno.h>
#include <mach/mach.h>
#include <stdio.h>
#include <string.h>
#include <sys/event.h>
#include <unistd.h>

/* xnu bsd/sys/event.h, private in the SDK */
struct kevent_qos_s {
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
int kevent_qos(int kq, const struct kevent_qos_s *changelist, int nchanges,
    struct kevent_qos_s *eventlist, int nevents, void *data_out,
    size_t *data_available, unsigned int flags);

static int passed, failed;

static void
expect(int ok, const char *what)
{
	printf("%s: %s\n", ok ? "ok" : "FAIL", what);
	if (ok)
		passed++;
	else
		failed++;
}

static mach_port_t
new_port(void)
{
	mach_port_t p = MACH_PORT_NULL;

	mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &p);
	mach_port_insert_right(mach_task_self(), p, p,
	    MACH_MSG_TYPE_MAKE_SEND);
	return (p);
}

/* A message of id with len bytes of body. */
static kern_return_t
send_id(mach_port_t p, int id, int len)
{
	struct {
		mach_msg_header_t h;
		char body[256];
	} m;

	memset(&m, 0, sizeof(m));
	m.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
	m.h.msgh_size = sizeof(m.h) + len;
	m.h.msgh_remote_port = p;
	m.h.msgh_id = id;
	return (mach_msg(&m.h, MACH_SEND_MSG, m.h.msgh_size, 0,
	    MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
}

/* Take one message off p without waiting; its id, or -1. */
static int
drain_one(mach_port_t p)
{
	struct {
		mach_msg_header_t h;
		char body[512];
	} m;

	if (mach_msg(&m.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(m), p,
	    0, MACH_PORT_NULL) != MACH_MSG_SUCCESS)
		return (-1);
	return (m.h.msgh_id);
}

static int
change(int kq, mach_port_t p, uint16_t flags, uint32_t fflags, void *buf,
    uint64_t size)
{
	struct kevent64_s ch;

	memset(&ch, 0, sizeof(ch));
	ch.ident = p;
	ch.filter = EVFILT_MACHPORT;
	ch.flags = flags;
	ch.fflags = fflags;
	ch.ext[0] = (uint64_t)(uintptr_t)buf;
	ch.ext[1] = size;
	return (kevent64(kq, &ch, 1, NULL, 0, 0, NULL));
}

static int
take(int kq, int ms, struct kevent64_s *ev)
{
	struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };

	memset(ev, 0, sizeof(*ev));
	return (kevent64(kq, NULL, 0, ev, 1, 0, &ts));
}

#define	RCV_OPTS	(MACH_RCV_MSG | MACH_RCV_LARGE)

int
main(void)
{
	struct kevent64_s ev;
	struct kevent_qos_s qch, qev;
	mach_port_t p;
	mach_msg_header_t *h;
	char buf[512] __attribute__((aligned(8)));
	char small[16] __attribute__((aligned(8)));
	char out[4096] __attribute__((aligned(8)));
	size_t avail;
	int kq, n, r;

	kq = kqueue();
	p = new_port();

	/* without MACH_RCV_MSG: the name, the message stays queued */
	r = change(kq, p, EV_ADD, 0, NULL, 0);
	expect(r == 0, "EV_ADD EVFILT_MACHPORT on a receive right");
	expect(take(kq, 50, &ev) == 0, "no event while the port is empty");
	send_id(p, 100, 8);
	n = take(kq, 500, &ev);
	expect(n == 1 && ev.ident == p && ev.data == p,
	    "queued message: event, data = the port's name");
	expect(drain_one(p) == 100, "the message is still on the port");
	expect(take(kq, 50, &ev) == 0, "no event once drained");

	/* direct receive into the knote's own buffer */
	r = change(kq, p, EV_ADD, RCV_OPTS, buf, sizeof(buf));
	expect(r == 0, "re-register with MACH_RCV_MSG and a buffer");
	send_id(p, 101, 16);
	n = take(kq, 500, &ev);
	h = (mach_msg_header_t *)buf;
	expect(n == 1 && ev.fflags == MACH_MSG_SUCCESS &&
	    ev.ext[0] == (uint64_t)(uintptr_t)buf && h->msgh_id == 101,
	    "direct receive: fflags 0, ext[0] the buffer, the message in it");
	expect(ev.ext[1] >= sizeof(*h) + 16, "ext[1] the received size");
	expect(drain_one(p) == -1, "the message was taken off the port");
	send_id(p, 102, 16);
	n = take(kq, 500, &ev);
	expect(n == 1 && ev.fflags == 0 && h->msgh_id == 102,
	    "the next message uses the registered buffer again");

	/* the trailer asked for (libdispatch checks the audit trailer) */
	change(kq, p, EV_ADD, RCV_OPTS |
	    MACH_RCV_TRAILER_TYPE(MACH_MSG_TRAILER_FORMAT_0) |
	    MACH_RCV_TRAILER_ELEMENTS(MACH_RCV_TRAILER_AUDIT), buf,
	    sizeof(buf));
	send_id(p, 110, 16);
	n = take(kq, 500, &ev);
	{
		mach_msg_audit_trailer_t *t = (mach_msg_audit_trailer_t *)
		    (buf + ((h->msgh_size + 3) & ~3));

		expect(n == 1 && ev.fflags == 0 && h->msgh_id == 110 &&
		    t->msgh_trailer_type == MACH_MSG_TRAILER_FORMAT_0 &&
		    t->msgh_trailer_size >= sizeof(*t),
		    "direct receive fills the audit trailer asked for");
	}
	change(kq, p, EV_ADD, RCV_OPTS, buf, sizeof(buf));

	/* a message queued before the knote is not lost at registration */
	change(kq, p, EV_DELETE, 0, NULL, 0);
	send_id(p, 103, 8);
	memset(buf, 0, sizeof(buf));
	change(kq, p, EV_ADD, RCV_OPTS, buf, sizeof(buf));
	n = take(kq, 500, &ev);
	expect(n == 1 && ev.fflags == 0 && h->msgh_id == 103,
	    "message queued before EV_ADD is delivered");

	/* too small a buffer: MACH_RCV_TOO_LARGE, size and name, kept */
	change(kq, p, EV_DELETE, 0, NULL, 0);
	change(kq, p, EV_ADD, RCV_OPTS | MACH_RCV_LARGE_IDENTITY, small,
	    sizeof(small));
	send_id(p, 104, 64);
	n = take(kq, 500, &ev);
	expect(n == 1 && ev.fflags == MACH_RCV_TOO_LARGE &&
	    ev.ext[1] >= sizeof(*h) + 64 && ev.data == p,
	    "small buffer: MACH_RCV_TOO_LARGE, ext[1] size, data the name");
	expect(drain_one(p) == 104, "the too-large message stays queued");
	change(kq, p, EV_DELETE, 0, NULL, 0);

	/* kevent_qos's data_out buffer, as libdispatch registers */
	memset(&qch, 0, sizeof(qch));
	qch.ident = p;
	qch.filter = EVFILT_MACHPORT;
	qch.flags = EV_ADD | EV_DISPATCH;
	qch.fflags = RCV_OPTS;
	r = kevent_qos(kq, &qch, 1, NULL, 0, NULL, NULL, 0);
	expect(r == 0, "kevent_qos EV_ADD, no buffer of its own");
	send_id(p, 105, 32);
	avail = sizeof(out);
	memset(&qev, 0, sizeof(qev));
	n = kevent_qos(kq, NULL, 0, &qev, 1, out, &avail, 0);
	h = (mach_msg_header_t *)out;
	expect(n == 1 && qev.fflags == 0 &&
	    qev.ext[0] == (uint64_t)(uintptr_t)out && h->msgh_id == 105,
	    "data_out: the message at the buffer's start, ext[0] there");
	expect(avail == sizeof(out) - ((qev.ext[1] + 7) & ~7ULL) &&
	    qev.ext[1] >= sizeof(*h) + 32,
	    "data_available: less the message, ext[1] its size");
	/* EV_DISPATCH: disabled until enabled again */
	send_id(p, 106, 8);
	avail = sizeof(out);
	n = kevent_qos(kq, NULL, 0, &qev, 1, out, &avail, 1 /* IMMEDIATE */);
	expect(n == 0, "EV_DISPATCH: no event until re-enabled");
	qch.flags = EV_ENABLE;
	memset(out, 0, sizeof(out));
	avail = sizeof(out);
	n = kevent_qos(kq, &qch, 1, &qev, 1, out, &avail, 0);
	expect(n == 1 && qev.fflags == 0 && h->msgh_id == 106,
	    "EV_ENABLE: the waiting message is received");
	qch.flags = EV_DELETE;
	kevent_qos(kq, &qch, 1, NULL, 0, NULL, NULL, 0);

	/* the receive right dies: EV_EOF */
	change(kq, p, EV_ADD, 0, NULL, 0);
	mach_port_mod_refs(mach_task_self(), p, MACH_PORT_RIGHT_RECEIVE, -1);
	n = take(kq, 1000, &ev);
	if (n != 1 || (ev.flags & EV_EOF) == 0)
		printf("  got %d event(s) (errno %d), flags 0x%x fflags 0x%x "
		    "data %lld\n", n, n < 0 ? errno : 0, ev.flags, ev.fflags,
		    (long long)ev.data);
	expect(n == 1 && (ev.flags & EV_EOF) != 0,
	    "receive right destroyed: EV_EOF");
	mach_port_deallocate(mach_task_self(), p);

	/* libdispatch's MACH_RECV source on a plain port */
	{
		mach_port_t q = new_port();
		dispatch_semaphore_t sem = dispatch_semaphore_create(0);
		dispatch_queue_t dq = dispatch_queue_create("kqporttest",
		    NULL);
		dispatch_source_t s = dispatch_source_create(
		    DISPATCH_SOURCE_TYPE_MACH_RECV, q, 0, dq);
		__block int got = -1;

		dispatch_source_set_event_handler(s, ^{
			int id = drain_one(q);

			if (id != -1) {
				got = id;
				dispatch_semaphore_signal(sem);
			}
		});
		dispatch_resume(s);
		usleep(100000);
		send_id(q, 107, 8);
		r = (int)dispatch_semaphore_wait(sem,
		    dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC));
		expect(r == 0 && got == 107,
		    "dispatch MACH_RECV source fires on a message");
		dispatch_source_cancel(s);
	}

	/*
	 * A sender blocked on a full queue goes on once kevent's direct
	 * receive takes a message (logd's firehose port, which every process
	 * registers with, filled up and stayed full).
	 */
	{
		mach_port_t f = new_port();
		mach_port_limits_t lim = { 1 };
		static char fbuf[512];
		__block kern_return_t skr = -1;
		dispatch_semaphore_t done = dispatch_semaphore_create(0);

		mach_port_set_attributes(mach_task_self(), f,
		    MACH_PORT_LIMITS_INFO, (mach_port_info_t)&lim,
		    MACH_PORT_LIMITS_INFO_COUNT);
		send_id(f, 201, 8);
		dispatch_async(dispatch_get_global_queue(0, 0), ^{
			skr = send_id(f, 202, 8);
			dispatch_semaphore_signal(done);
		});
		usleep(200000);
		expect(dispatch_semaphore_wait(done, DISPATCH_TIME_NOW) != 0,
		    "queue limit 1, full: a second sender waits");
		change(kq, f, EV_ADD, RCV_OPTS, fbuf, sizeof(fbuf));
		/* past what earlier checks left on the kqueue */
		while ((n = take(kq, 1000, &ev)) == 1 && ev.ident != f)
			continue;
		r = (int)dispatch_semaphore_wait(done,
		    dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC));
		if (n != 1 || r != 0)
			printf("  %d event(s): ident 0x%llx (port 0x%x), flags "
			    "0x%x, fflags 0x%x, ext %llx/%llx (buffer %p), "
			    "id %d; sender %s (0x%x)\n", n,
			    (unsigned long long)ev.ident, f, ev.flags,
			    ev.fflags, (unsigned long long)ev.ext[0],
			    (unsigned long long)ev.ext[1], fbuf,
			    ((mach_msg_header_t *)fbuf)->msgh_id,
			    r == 0 ? "done" : "still waiting", skr);
		expect(n == 1 && ((mach_msg_header_t *)fbuf)->msgh_id == 201 &&
		    r == 0 && skr == KERN_SUCCESS,
		    "kevent receives the first: the sender goes on");
		change(kq, f, EV_DELETE, 0, NULL, 0);
		expect(drain_one(f) == 202, "and its message is queued");
		mach_port_mod_refs(mach_task_self(), f, MACH_PORT_RIGHT_RECEIVE,
		    -1);
		mach_port_deallocate(mach_task_self(), f);
	}

	/* the same through a port set's knote (launchd watches sets) */
	{
		mach_port_t f = new_port(), set = MACH_PORT_NULL;
		mach_port_limits_t lim = { 1 };
		static char sbuf[512];
		__block kern_return_t skr = -1;
		dispatch_semaphore_t done = dispatch_semaphore_create(0);

		mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_PORT_SET,
		    &set);
		mach_port_insert_member(mach_task_self(), f, set);
		mach_port_set_attributes(mach_task_self(), f,
		    MACH_PORT_LIMITS_INFO, (mach_port_info_t)&lim,
		    MACH_PORT_LIMITS_INFO_COUNT);
		send_id(f, 301, 8);
		dispatch_async(dispatch_get_global_queue(0, 0), ^{
			skr = send_id(f, 302, 8);
			dispatch_semaphore_signal(done);
		});
		usleep(200000);
		change(kq, set, EV_ADD, RCV_OPTS, sbuf, sizeof(sbuf));
		while ((n = take(kq, 1000, &ev)) == 1 && ev.ident != set)
			continue;
		r = (int)dispatch_semaphore_wait(done,
		    dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC));
		if (n != 1 || r != 0 || skr != KERN_SUCCESS ||
		    ((mach_msg_header_t *)sbuf)->msgh_id != 301)
			printf("  %d event(s): ident 0x%llx (set 0x%x), flags "
			    "0x%x, fflags 0x%x, id %d; sender %s (0x%x)\n", n,
			    (unsigned long long)ev.ident, set, ev.flags,
			    ev.fflags, ((mach_msg_header_t *)sbuf)->msgh_id,
			    r == 0 ? "done" : "still waiting", skr);
		expect(n == 1 && ((mach_msg_header_t *)sbuf)->msgh_id == 301 &&
		    r == 0 && skr == KERN_SUCCESS,
		    "a port set's knote receives the first: the sender goes on");
		change(kq, set, EV_DELETE, 0, NULL, 0);
		expect(drain_one(f) == 302, "and its message is queued");
		mach_port_mod_refs(mach_task_self(), set,
		    MACH_PORT_RIGHT_PORT_SET, -1);
		mach_port_mod_refs(mach_task_self(), f, MACH_PORT_RIGHT_RECEIVE,
		    -1);
		mach_port_deallocate(mach_task_self(), f);
	}

	printf("kqporttest: %d/%d passed\n", passed, passed + failed);
	return (failed != 0);
}
