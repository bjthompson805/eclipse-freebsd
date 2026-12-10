/*
 * sptest: MACH_NOTIFY_SEND_POSSIBLE, as xnu: an immediate request fires at
 * once on a queue with room; on a full queue it is armed and fires when a
 * message is received; a delayed request is armed by a MACH_SEND_NOTIFY
 * send that finds the queue full; a request on a port that dies gives a
 * dead-name notification. notifyd arms one on every client port.
 */
#include <mach/mach.h>
#include <stdio.h>
#include <string.h>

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

struct note {
	mach_msg_header_t	h;
	NDR_record_t		ndr;
	mach_port_name_t	port;
	mach_msg_trailer_t	trailer;
	char			pad[64];
};

/* A notification on n within ms: its id (or 0) and port name. */
static int
take(mach_port_t n, int ms, mach_port_name_t *name)
{
	struct note m;

	memset(&m, 0, sizeof(m));
	if (mach_msg(&m.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(m), n,
	    ms, MACH_PORT_NULL) != MACH_MSG_SUCCESS)
		return (0);
	*name = m.port;
	return (m.h.msgh_id);
}

static mach_msg_return_t
send1(mach_port_t p, mach_msg_option_t extra)
{
	mach_msg_header_t h;

	memset(&h, 0, sizeof(h));
	h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
	h.msgh_size = sizeof(h);
	h.msgh_remote_port = p;
	h.msgh_id = 1000;
	return (mach_msg(&h, MACH_SEND_MSG | MACH_SEND_TIMEOUT | extra,
	    sizeof(h), 0, MACH_PORT_NULL, 0, MACH_PORT_NULL));
}

static void
recv1(mach_port_t p)
{
	struct note m;

	(void)mach_msg(&m.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(m), p,
	    100, MACH_PORT_NULL);
}

static mach_port_t
qport(void)
{
	mach_port_options_t o = { .flags = MPO_QLIMIT | MPO_INSERT_SEND_RIGHT,
	    .mpl.mpl_qlimit = 1 };
	mach_port_t p = MACH_PORT_NULL;

	mach_port_construct(mach_task_self(), &o, 0, &p);
	return (p);
}

int
main(void)
{
	mach_port_t n = MACH_PORT_NULL, p, prev;
	mach_port_name_t name;
	kern_return_t kr;
	int id;

	mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &n);
	p = qport();

	/* immediate, the queue has room: fires at once */
	prev = MACH_PORT_NULL;
	kr = mach_port_request_notification(mach_task_self(), p,
	    MACH_NOTIFY_SEND_POSSIBLE, 1, n, MACH_MSG_TYPE_MAKE_SEND_ONCE,
	    &prev);
	id = take(n, 500, &name);
	expect(kr == KERN_SUCCESS && prev == MACH_PORT_NULL &&
	    id == MACH_NOTIFY_SEND_POSSIBLE && name == p,
	    "immediate request, room in the queue: notified at once");

	/* immediate, the queue is full: armed, fires on a receive */
	expect(send1(p, 0) == MACH_MSG_SUCCESS, "fill the queue (limit 1)");
	expect(send1(p, 0) == MACH_SEND_TIMED_OUT, "a full queue times out");
	kr = mach_port_request_notification(mach_task_self(), p,
	    MACH_NOTIFY_SEND_POSSIBLE, 1, n, MACH_MSG_TYPE_MAKE_SEND_ONCE,
	    &prev);
	expect(kr == KERN_SUCCESS && take(n, 100, &name) == 0,
	    "immediate request, full queue: armed, nothing yet");
	recv1(p);
	id = take(n, 500, &name);
	expect(id == MACH_NOTIFY_SEND_POSSIBLE && name == p,
	    "a receive from the port sends it");

	/* delayed: armed by a MACH_SEND_NOTIFY send on a full queue */
	kr = mach_port_request_notification(mach_task_self(), p,
	    MACH_NOTIFY_SEND_POSSIBLE, 0, n, MACH_MSG_TYPE_MAKE_SEND_ONCE,
	    &prev);
	expect(kr == KERN_SUCCESS && take(n, 100, &name) == 0,
	    "delayed request (sync 0): nothing yet");
	send1(p, 0);
	recv1(p);
	expect(take(n, 100, &name) == 0,
	    "a receive doesn't fire a request that isn't armed");
	send1(p, 0);
	expect(send1(p, MACH_SEND_NOTIFY) == MACH_SEND_TIMED_OUT,
	    "MACH_SEND_NOTIFY on the full queue times out (and arms)");
	recv1(p);
	id = take(n, 500, &name);
	expect(id == MACH_NOTIFY_SEND_POSSIBLE && name == p,
	    "then the receive sends it");

	/* the port dies with a request: dead-name notification */
	kr = mach_port_request_notification(mach_task_self(), p,
	    MACH_NOTIFY_SEND_POSSIBLE, 0, n, MACH_MSG_TYPE_MAKE_SEND_ONCE,
	    &prev);
	mach_port_mod_refs(mach_task_self(), p, MACH_PORT_RIGHT_RECEIVE, -1);
	id = take(n, 500, &name);
	expect(kr == KERN_SUCCESS && id == MACH_NOTIFY_DEAD_NAME && name == p,
	    "the port dies: a dead-name notification");
	printf("sptest: %d/%d passed\n", passed, passed + failed);
	return (failed != 0);
}
