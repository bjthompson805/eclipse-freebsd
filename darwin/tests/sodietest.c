/*
 * sodietest: a server process that exits holding a request's reply right
 * (a send-once right): the client waiting on its reply port gets
 * MACH_NOTIFY_SEND_ONCE (id 71), as xnu sends when the server's space is
 * destroyed.  It is what xpc's synchronous calls rely on to fail when the
 * server dies (bluetoothd restarts every 10 s in the Apple root, with
 * clients mid-call).
 *   1. the server received the request, then exits without replying;
 *   2. the request is still queued on the server's port when it exits.
 * The child gets the parent's port as its bootstrap port, which fork
 * passes on (Apple's libSystem has no usable mach_ports_lookup), and
 * sends its server port through it.  Build: semtest.sh sodietest; runs
 * under Darling and in the Apple jail.
 */
#include <mach/mach.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>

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
port(void)
{
	mach_port_t p;

	mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &p);
	mach_port_insert_right(mach_task_self(), p, p, MACH_MSG_TYPE_MAKE_SEND);
	return (p);
}

struct portmsg {
	mach_msg_header_t h;
	mach_msg_body_t b;
	mach_msg_port_descriptor_t d;
};

struct rcv {
	mach_msg_header_t h;
	char body[256];
};

/* the child: its server port to the parent, then (TAKE) receive a request
 * and exit holding its reply right, or exit with the request queued */
static void
server(int take)
{
	mach_port_t parent = MACH_PORT_NULL, s = port();
	struct portmsg m;
	struct rcv r;

	if (task_get_bootstrap_port(mach_task_self(), &parent) !=
	    KERN_SUCCESS || parent == MACH_PORT_NULL)
		_exit(10);
	memset(&m, 0, sizeof(m));
	m.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0) |
	    MACH_MSGH_BITS_COMPLEX;
	m.h.msgh_size = sizeof(m);
	m.h.msgh_remote_port = parent;
	m.b.msgh_descriptor_count = 1;
	m.d.name = s;
	m.d.disposition = MACH_MSG_TYPE_MAKE_SEND;
	m.d.type = MACH_MSG_PORT_DESCRIPTOR;
	if (mach_msg(&m.h, MACH_SEND_MSG, sizeof(m), 0, MACH_PORT_NULL, 0,
	    MACH_PORT_NULL) != MACH_MSG_SUCCESS)
		_exit(11);
	if (take) {
		if (mach_msg(&r.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
		    sizeof(r), s, 5000, MACH_PORT_NULL) != MACH_MSG_SUCCESS)
			_exit(12);
	} else
		usleep(300000);		/* the request arrives, unreceived */
	_exit(0);
}

static void
one(int take)
{
	mach_port_t reg = port(), reply = port(), bs = MACH_PORT_NULL, s;
	struct {
		struct portmsg m;
		char trailer[128];
	} got;
	struct rcv r;
	mach_msg_header_t req;
	mach_msg_return_t mr;
	pid_t pid;
	int status;
	char what[160];

	task_get_bootstrap_port(mach_task_self(), &bs);
	task_set_bootstrap_port(mach_task_self(), reg);
	if ((pid = fork()) == 0)
		server(take);
	task_set_bootstrap_port(mach_task_self(), bs);
	mr = mach_msg(&got.m.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(got),
	    reg, 5000, MACH_PORT_NULL);
	s = got.m.d.name;
	expect(mr == MACH_MSG_SUCCESS && s != MACH_PORT_NULL,
	    "the server's port comes through the parent's");
	memset(&req, 0, sizeof(req));
	req.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,
	    MACH_MSG_TYPE_MAKE_SEND_ONCE);
	req.msgh_size = sizeof(req);
	req.msgh_remote_port = s;
	req.msgh_local_port = reply;
	req.msgh_id = 1234;
	mr = mach_msg(&req, MACH_SEND_MSG, sizeof(req), 0, MACH_PORT_NULL, 0,
	    MACH_PORT_NULL);
	expect(mr == MACH_MSG_SUCCESS, "the request is sent");
	mr = mach_msg(&r.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(r),
	    reply, 5000, MACH_PORT_NULL);
	snprintf(what, sizeof(what), "server %s exits: the reply port gets "
	    "MACH_NOTIFY_SEND_ONCE (got %#x, id %d)", take ?
	    "holding the request" : "with the request queued", mr,
	    mr == MACH_MSG_SUCCESS ? r.h.msgh_id : -1);
	expect(mr == MACH_MSG_SUCCESS &&
	    r.h.msgh_id == MACH_NOTIFY_SEND_ONCE, what);
	waitpid(pid, &status, 0);
	snprintf(what, sizeof(what), "the server ran to its exit (status %#x)",
	    status);
	expect(WIFEXITED(status) && WEXITSTATUS(status) == 0, what);
}

int
main(void)
{

	one(1);
	one(0);
	printf("sodietest: %d/%d passed\n", passed, passed + failed);
	return (failed != 0);
}
