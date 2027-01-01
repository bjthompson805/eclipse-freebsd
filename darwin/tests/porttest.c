/*
 * porttest: mach_port_construct/destruct and port-set membership as xnu
 * (a port in any number of sets), the calls CFRunLoop's modes and
 * libdispatch use; plus gethostuuid.
 */
#include <mach/mach.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <uuid/uuid.h>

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

static void
expect_kr(kern_return_t kr, kern_return_t want, const char *what)
{
	char buf[160];

	snprintf(buf, sizeof(buf), "%s (0x%x)", what, kr);
	expect(kr == want, buf);
}

typedef struct {
	mach_msg_header_t	header;
	int			value;
} msg_t;

typedef struct {
	mach_msg_header_t	header;
	int			value;
	mach_msg_trailer_t	trailer;
} rcv_t;

static kern_return_t
send_value(mach_port_t port, int value)
{
	msg_t m;

	memset(&m, 0, sizeof(m));
	m.header.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0);
	m.header.msgh_size = sizeof(m);
	m.header.msgh_remote_port = port;
	m.header.msgh_id = 1000 + value;
	m.value = value;
	return (mach_msg(&m.header, MACH_SEND_MSG, sizeof(m), 0,
	    MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
}

/*
 * mach_port_assert_attributes (MIG 3242 in macOS 27's libsystem_kernel;
 * Darling's SDK predates it), sent by hand as that MIG stub does: name,
 * flavor, then an inline natural_t array.
 */
#define	MACH_PORT_GUARD_INFO_FLAVOR	8
static kern_return_t
assert_attributes(mach_port_t task, mach_port_name_t name, int flavor,
    uint64_t guard, int count)
{
	union {
		struct {
			mach_msg_header_t	head;
			NDR_record_t		ndr;
			mach_port_name_t	name;
			int			flavor;
			mach_msg_type_number_t	count;
			integer_t		info[17];
		} req;
		struct {
			mach_msg_header_t	head;
			NDR_record_t		ndr;
			kern_return_t		ret;
			mach_msg_trailer_t	trailer;
		} rep;
	} m;
	mach_port_t reply = mig_get_reply_port();
	kern_return_t kr;

	memset(&m, 0, sizeof(m));
	m.req.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,
	    MACH_MSG_TYPE_MAKE_SEND_ONCE);
	m.req.head.msgh_size = sizeof(m.req) - 4 * (17 - count);
	m.req.head.msgh_remote_port = task;
	m.req.head.msgh_local_port = reply;
	m.req.head.msgh_id = 3242;
	m.req.ndr = NDR_record;
	m.req.name = name;
	m.req.flavor = flavor;
	m.req.count = count;
	memcpy(m.req.info, &guard, sizeof(guard));
	kr = mach_msg(&m.req.head, MACH_SEND_MSG | MACH_RCV_MSG,
	    m.req.head.msgh_size, sizeof(m), reply, MACH_MSG_TIMEOUT_NONE,
	    MACH_PORT_NULL);
	if (kr != KERN_SUCCESS)
		return (kr);
	if (m.rep.head.msgh_id != 3342)
		return (MIG_REPLY_MISMATCH);
	return (m.rep.ret);
}

/*
 * host_set_atm_diagnostic_flag (225, flag in) and
 * host_get_atm_diagnostic_flag (226, *flagp out), by hand on the host
 * port: the routines' return code, or mach_msg's.
 */
static kern_return_t
atm_flag(int id, uint32_t flag, uint32_t *flagp)
{
#pragma pack(push, 4)
	union {
		struct {
			mach_msg_header_t	head;
			NDR_record_t		ndr;
			uint32_t		flag;
		} req;
		struct {
			mach_msg_header_t	head;
			NDR_record_t		ndr;
			kern_return_t		ret;
			uint32_t		flag;
			mach_msg_trailer_t	trailer;
		} rep;
	} m;
#pragma pack(pop)
	mach_port_t reply = mig_get_reply_port();
	kern_return_t kr;

	memset(&m, 0, sizeof(m));
	m.req.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,
	    MACH_MSG_TYPE_MAKE_SEND_ONCE);
	m.req.head.msgh_size = id == 225 ? sizeof(m.req) :
	    sizeof(mach_msg_header_t);
	m.req.head.msgh_remote_port = mach_host_self();
	m.req.head.msgh_local_port = reply;
	m.req.head.msgh_id = id;
	m.req.ndr = NDR_record;
	m.req.flag = flag;
	kr = mach_msg(&m.req.head, MACH_SEND_MSG | MACH_RCV_MSG,
	    m.req.head.msgh_size, sizeof(m), reply, MACH_MSG_TIMEOUT_NONE,
	    MACH_PORT_NULL);
	if (kr != KERN_SUCCESS)
		return (kr);
	if (m.rep.head.msgh_id != id + 100)
		return (MIG_REPLY_MISMATCH);
	if (m.rep.ret == KERN_SUCCESS && flagp != NULL)
		*flagp = m.rep.flag;
	return (m.rep.ret);
}

/*
 * mach_port_is_connection_for_service (MIG 3240 in macOS 27), by hand:
 * two names in, a 64-bit filter policy id out.  libxpc asks it for each
 * message a service's listener receives.
 */
static kern_return_t
is_connection_for_service(mach_port_t task, mach_port_name_t conn,
    mach_port_name_t service, uint64_t *policy)
{
#pragma pack(push, 4)
	union {
		struct {
			mach_msg_header_t	head;
			NDR_record_t		ndr;
			mach_port_name_t	conn;
			mach_port_name_t	service;
		} req;
		struct {
			mach_msg_header_t	head;
			NDR_record_t		ndr;
			kern_return_t		ret;
			uint64_t		policy;
			mach_msg_trailer_t	trailer;
		} rep;
	} m;
#pragma pack(pop)
	mach_port_t reply = mig_get_reply_port();
	kern_return_t kr;

	memset(&m, 0, sizeof(m));
	m.req.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,
	    MACH_MSG_TYPE_MAKE_SEND_ONCE);
	m.req.head.msgh_size = sizeof(m.req);
	m.req.head.msgh_remote_port = task;
	m.req.head.msgh_local_port = reply;
	m.req.head.msgh_id = 3240;
	m.req.ndr = NDR_record;
	m.req.conn = conn;
	m.req.service = service;
	kr = mach_msg(&m.req.head, MACH_SEND_MSG | MACH_RCV_MSG,
	    m.req.head.msgh_size, sizeof(m), reply, MACH_MSG_TIMEOUT_NONE,
	    MACH_PORT_NULL);
	if (kr != KERN_SUCCESS)
		return (kr);
	if (m.rep.head.msgh_id != 3340)
		return (MIG_REPLY_MISMATCH);
	if (m.rep.ret == KERN_SUCCESS && policy != NULL)
		*policy = m.rep.policy;
	return (m.rep.ret);
}

/* Receive with a timeout (ms) on a port or set; the value, or -1. */
static int
receive_value(mach_port_t name, mach_msg_timeout_t ms, mach_port_t *from)
{
	rcv_t r;
	kern_return_t kr;

	memset(&r, 0, sizeof(r));
	kr = mach_msg(&r.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
	    sizeof(r), name, ms, MACH_PORT_NULL);
	if (kr != KERN_SUCCESS)
		return (-1);
	if (from != NULL)
		*from = r.header.msgh_local_port;
	return (r.value);
}

static int
set_has(mach_port_t set, mach_port_t port)
{
	mach_port_name_array_t members;
	mach_msg_type_number_t n, i;
	kern_return_t kr;
	int found = 0;

	kr = mach_port_get_set_status(mach_task_self(), set, &members, &n);
	if (kr != KERN_SUCCESS) {
		printf("  get_set_status(0x%x): 0x%x\n", set, kr);
		return (-1);
	}
	for (i = 0; i < n; i++)
		if (members[i] == port)
			found = 1;
	vm_deallocate(mach_task_self(), (vm_address_t)members,
	    n * sizeof(*members));
	return (found);
}

static int
in_a_set(mach_port_t port)
{
	mach_port_status_t st;
	mach_msg_type_number_t cnt = MACH_PORT_RECEIVE_STATUS_COUNT;

	if (mach_port_get_attributes(mach_task_self(), port,
	    MACH_PORT_RECEIVE_STATUS, (mach_port_info_t)&st, &cnt) !=
	    KERN_SUCCESS)
		return (-1);
	return (st.mps_pset);
}

static mach_port_t blocked_set;
static int blocked_value = -2;

static void *
blocked_receiver(void *arg)
{

	blocked_value = receive_value(blocked_set, 5000, NULL);
	return (NULL);
}

/*
 * A thread blocked receiving on a port whose receive right another thread
 * destroys: xnu wakes it with MACH_RCV_PORT_DIED.  libxpc fails a pending
 * synchronous call that way (its reply port goes), and a receiver left
 * waiting hung forever (bluetoothd's SecItemCopyMatching, 2026-12-15).
 */
static mach_port_t dying_port;
static kern_return_t dying_kr;

static void *
dying_receiver(void *arg)
{
	rcv_t r;

	(void)arg;
	memset(&r, 0, sizeof(r));
	dying_kr = mach_msg(&r.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
	    sizeof(r), dying_port, 5000, MACH_PORT_NULL);
	return (NULL);
}

/*
 * What launchd does with a service's port (xnu-12377): construct it
 * strictly guarded (type in flags), ask for its port-destroyed
 * notification, unguard it and pass the receive right on.  Here it goes to
 * a port that is then destroyed, which destroys the right and sends the
 * notification.  The right comes back under its name; with want
 * KERN_SUCCESS the guard must be back (asserting it succeeds and the
 * strict guard reads as context 0), with KERN_INVALID_ARGUMENT not.
 */
#define	MPO_SERVICE_PORT	0x400

static void
pd_round_trip(uint32_t type, kern_return_t want, const char *what)
{
	mach_port_t self = mach_task_self(), sp, pd, q, prev;
	const uint64_t g = 0x2b;
	mach_port_options_t opts;
	mach_port_context_t ctx = 1;
	struct {
		mach_msg_header_t h;
		mach_msg_body_t b;
		mach_msg_port_descriptor_t p;
	} sm;
	struct {
		mach_port_destroyed_notification_t n;
		char slack[64];
	} rm;
	kern_return_t kr;
	char buf[160];

	memset(&opts, 0, sizeof(opts));
	opts.flags = MPO_CONTEXT_AS_GUARD | MPO_STRICT | MPO_INSERT_SEND_RIGHT |
	    type;
	kr = mach_port_construct(self, &opts, g, &sp);
	if (kr == KERN_SUCCESS)
		kr = mach_port_allocate(self, MACH_PORT_RIGHT_RECEIVE, &pd);
	if (kr == KERN_SUCCESS)
		kr = mach_port_request_notification(self, sp,
		    MACH_NOTIFY_PORT_DESTROYED, 0, pd,
		    MACH_MSG_TYPE_MAKE_SEND_ONCE, &prev);
	if (kr == KERN_SUCCESS)
		kr = mach_port_unguard(self, sp, g);
	if (kr == KERN_SUCCESS)
		kr = mach_port_allocate(self, MACH_PORT_RIGHT_RECEIVE, &q);
	if (kr != KERN_SUCCESS) {
		snprintf(buf, sizeof(buf), "%s: setup (0x%x)", what, kr);
		expect(0, buf);
		return;
	}
	memset(&sm, 0, sizeof(sm));
	sm.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0) |
	    MACH_MSGH_BITS_COMPLEX;
	sm.h.msgh_size = sizeof(sm);
	sm.h.msgh_remote_port = q;
	sm.b.msgh_descriptor_count = 1;
	sm.p.name = sp;
	sm.p.disposition = MACH_MSG_TYPE_MOVE_RECEIVE;
	sm.p.type = MACH_MSG_PORT_DESCRIPTOR;
	kr = mach_msg(&sm.h, MACH_SEND_MSG, sizeof(sm), 0, MACH_PORT_NULL,
	    MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
	if (kr == KERN_SUCCESS)
		kr = mach_port_mod_refs(self, q, MACH_PORT_RIGHT_RECEIVE, -1);
	memset(&rm, 0, sizeof(rm));
	if (kr == KERN_SUCCESS)
		kr = mach_msg(&rm.n.not_header, MACH_RCV_MSG | MACH_RCV_TIMEOUT,
		    0, sizeof(rm), pd, 1000, MACH_PORT_NULL);
	if (kr != KERN_SUCCESS ||
	    rm.n.not_header.msgh_id != MACH_NOTIFY_PORT_DESTROYED ||
	    rm.n.not_port.name != sp) {
		snprintf(buf, sizeof(buf), "%s: the notification (0x%x, id %d, "
		    "name 0x%x for 0x%x)", what, kr, rm.n.not_header.msgh_id,
		    rm.n.not_port.name, sp);
		expect(0, buf);
		return;
	}
	kr = assert_attributes(self, sp, MACH_PORT_GUARD_INFO_FLAVOR, g, 2);
	if (kr == KERN_SUCCESS)
		(void)mach_port_get_context(self, sp, &ctx);
	snprintf(buf, sizeof(buf), "%s (0x%x, context 0x%llx)", what, kr,
	    (unsigned long long)ctx);
	expect(kr == want && (want != KERN_SUCCESS || ctx == 0), buf);
	(void)mach_port_destruct(self, sp, -1, want == KERN_SUCCESS ? g : 0);
	(void)mach_port_mod_refs(self, pd, MACH_PORT_RIGHT_RECEIVE, -1);
}

int
main(void)
{
	mach_port_t self = mach_task_self();
	mach_port_options_t opts;
	mach_port_t port, setA, setB, p2, from;
	mach_port_type_t type;
	mach_port_limits_t lim;
	mach_msg_type_number_t cnt;
	mach_port_context_t ctx;
	const uint64_t guard = 0x6775617264ULL;
	pthread_t th;
	uuid_t u, zero;
	struct timespec ts = { 0, 0 };
	kern_return_t kr;

	/* construct: guarded receive right + send right + qlimit */
	memset(&opts, 0, sizeof(opts));
	opts.flags = MPO_CONTEXT_AS_GUARD | MPO_INSERT_SEND_RIGHT | MPO_QLIMIT;
	opts.mpl.mpl_qlimit = 3;
	kr = mach_port_construct(self, &opts, guard, &port);
	expect_kr(kr, KERN_SUCCESS, "construct guarded, send right, qlimit 3");
	kr = mach_port_type(self, port, &type);
	expect(kr == KERN_SUCCESS && (type & MACH_PORT_TYPE_SEND_RECEIVE) ==
	    MACH_PORT_TYPE_SEND_RECEIVE, "construct: name has send+receive");
	cnt = MACH_PORT_LIMITS_INFO_COUNT;
	kr = mach_port_get_attributes(self, port, MACH_PORT_LIMITS_INFO,
	    (mach_port_info_t)&lim, &cnt);
	expect(kr == KERN_SUCCESS && lim.mpl_qlimit == 3, "construct: qlimit 3");
	kr = mach_port_get_context(self, port, &ctx);
	expect(kr == KERN_SUCCESS && ctx == guard, "construct: context = guard");
	kr = mach_port_construct(self, &(mach_port_options_t){
	    .flags = MPO_TG_BLOCK_TRACKING }, 0, &p2);
	expect_kr(kr, KERN_DENIED, "construct MPO_TG_BLOCK_TRACKING denied");

	/*
	 * Traps -76 and -40 called directly (libsystem falls back to MIG on
	 * MACH_SEND_INVALID_DEST, so the calls above pass either way).
	 */
	type = 0;
	kr = _kernelrpc_mach_port_type_trap(self, port, &type);
	expect(kr == KERN_SUCCESS && (type & MACH_PORT_TYPE_SEND_RECEIVE) ==
	    MACH_PORT_TYPE_SEND_RECEIVE, "type trap (-76): send+receive");
	kr = _kernelrpc_mach_port_type_trap(port, port, &type);
	expect_kr(kr, MACH_SEND_INVALID_DEST, "type trap: target not a task");
	cnt = 100;		/* clamped to 17, then the flavor's count */
	memset(&lim, 0, sizeof(lim));
	kr = _kernelrpc_mach_port_get_attributes_trap(self, port,
	    MACH_PORT_LIMITS_INFO, (mach_port_info_t)&lim, &cnt);
	expect(kr == KERN_SUCCESS && lim.mpl_qlimit == 3 &&
	    cnt == MACH_PORT_LIMITS_INFO_COUNT,
	    "get_attributes trap (-40): qlimit 3, count 1");
	kr = _kernelrpc_mach_port_get_attributes_trap(self, port,
	    MACH_PORT_LIMITS_INFO, (mach_port_info_t)&lim,
	    (mach_msg_type_number_t *)8);
	expect_kr(kr, MACH_SEND_INVALID_DATA, "get_attributes trap: bad count");

	/*
	 * Trap -77 through libsystem: a dead-name request on a name that holds
	 * the receive right, as launchd makes for its own bootstrap port. It
	 * was KERN_INVALID_VALUE while darwin.ko passed xnu's arguments (target
	 * first) to NextBSD's handler (no target) one off.
	 */
	{
		mach_port_t np, prev = MACH_PORT_NULL;

		mach_port_allocate(self, MACH_PORT_RIGHT_RECEIVE, &np);
		kr = mach_port_request_notification(self, port,
		    MACH_NOTIFY_DEAD_NAME, 1, np, MACH_MSG_TYPE_MAKE_SEND_ONCE,
		    &prev);
		expect(kr == KERN_SUCCESS && prev == MACH_PORT_NULL,
		    "request_notification DEAD_NAME on a receive right (-77)");
		kr = _kernelrpc_mach_port_request_notification_trap(port, port,
		    MACH_NOTIFY_DEAD_NAME, 1, np, MACH_MSG_TYPE_MAKE_SEND_ONCE,
		    &prev);
		expect_kr(kr, MACH_SEND_INVALID_DEST,
		    "request_notification trap: target not a task");
		/* cancel: the send-once right registered above comes back */
		kr = mach_port_request_notification(self, port,
		    MACH_NOTIFY_DEAD_NAME, 0, MACH_PORT_NULL,
		    MACH_MSG_TYPE_MAKE_SEND_ONCE, &prev);
		expect(kr == KERN_SUCCESS && prev != MACH_PORT_NULL,
		    "request_notification cancel returns the previous right");
		if (prev != MACH_PORT_NULL)
			mach_port_deallocate(self, prev);
		mach_port_mod_refs(self, np, MACH_PORT_RIGHT_RECEIVE, -1);
	}

	/* one port in two sets */
	kr = mach_port_allocate(self, MACH_PORT_RIGHT_PORT_SET, &setA);
	expect_kr(kr, KERN_SUCCESS, "allocate set A");
	kr = mach_port_allocate(self, MACH_PORT_RIGHT_PORT_SET, &setB);
	expect_kr(kr, KERN_SUCCESS, "allocate set B");
	expect(in_a_set(port) == 0, "receive status: in no set");
	kr = mach_port_insert_member(self, port, setA);
	expect_kr(kr, KERN_SUCCESS, "insert_member A");
	kr = mach_port_insert_member(self, port, setB);
	expect_kr(kr, KERN_SUCCESS, "insert_member B (still in A)");
	kr = mach_port_insert_member(self, port, setA);
	expect_kr(kr, KERN_ALREADY_IN_SET, "insert_member A again");
	expect(set_has(setA, port) == 1 && set_has(setB, port) == 1,
	    "get_set_status: in A and in B");
	expect(in_a_set(port) == 1, "receive status: in a set (1)");

	/* messages through each set */
	send_value(port, 1);
	send_value(port, 2);
	from = MACH_PORT_NULL;
	expect(receive_value(setA, 0, &from) == 1 && from == port,
	    "receive through A: first message, from the port");
	expect(receive_value(setB, 0, NULL) == 2, "receive through B: second");
	expect(receive_value(setA, 0, NULL) == -1, "A empty: times out");

	/* a thread blocked on B wakes for a send */
	blocked_set = setB;
	pthread_create(&th, NULL, blocked_receiver, NULL);
	usleep(200 * 1000);
	send_value(port, 3);
	pthread_join(th, NULL);
	expect(blocked_value == 3, "blocked receiver on B woken by a send");

	/* a thread blocked on a port whose receive right goes */
	kr = mach_port_allocate(self, MACH_PORT_RIGHT_RECEIVE, &dying_port);
	expect_kr(kr, KERN_SUCCESS, "allocate a port to destroy");
	dying_kr = 0;
	pthread_create(&th, NULL, dying_receiver, NULL);
	usleep(200 * 1000);
	mach_port_mod_refs(self, dying_port, MACH_PORT_RIGHT_RECEIVE, -1);
	pthread_join(th, NULL);
	printf("  blocked receive on a destroyed port: 0x%x\n", dying_kr);
	expect(dying_kr == MACH_RCV_PORT_DIED,
	    "blocked receiver woken by its port's destruction (PORT_DIED)");

	/* extract, move */
	kr = mach_port_extract_member(self, port, setA);
	expect_kr(kr, KERN_SUCCESS, "extract_member A");
	kr = mach_port_extract_member(self, port, setA);
	expect_kr(kr, KERN_NOT_IN_SET, "extract_member A again");
	expect(set_has(setA, port) == 0 && set_has(setB, port) == 1,
	    "after extract: only in B");
	kr = mach_port_insert_member(self, port, setA);
	expect_kr(kr, KERN_SUCCESS, "insert_member A back");
	kr = mach_port_move_member(self, port, setA);
	expect_kr(kr, KERN_SUCCESS, "move_member to A");
	expect(set_has(setA, port) == 1 && set_has(setB, port) == 0,
	    "move_member: only in A");
	kr = mach_port_move_member(self, port, MACH_PORT_NULL);
	expect_kr(kr, KERN_SUCCESS, "move_member to none");
	kr = mach_port_move_member(self, port, MACH_PORT_NULL);
	expect_kr(kr, KERN_NOT_IN_SET, "move_member to none again");

	/* destroying one set leaves the other membership */
	mach_port_insert_member(self, port, setA);
	mach_port_insert_member(self, port, setB);
	kr = mach_port_mod_refs(self, setA, MACH_PORT_RIGHT_PORT_SET, -1);
	expect_kr(kr, KERN_SUCCESS, "destroy set A");
	expect(set_has(setB, port) == 1 && in_a_set(port) == 1,
	    "port still in B");
	send_value(port, 4);
	expect(receive_value(setB, 0, NULL) == 4, "receive through B after");

	/* destruct */
	kr = mach_port_destruct(self, port, -1, guard + 1);
	expect_kr(kr, KERN_INVALID_ARGUMENT, "destruct with the wrong guard");
	kr = mach_port_destruct(self, port, -1, guard);
	expect_kr(kr, KERN_SUCCESS, "destruct with the guard, srdelta -1");
	kr = mach_port_type(self, port, &type);
	expect(kr == KERN_INVALID_NAME, "name gone after destruct");
	expect(set_has(setB, port) == 0, "destructed port left set B");
	mach_port_mod_refs(self, setB, MACH_PORT_RIGHT_PORT_SET, -1);

	/* plain construct; destruct with no send delta */
	memset(&opts, 0, sizeof(opts));
	kr = mach_port_construct(self, &opts, 0x1234, &p2);
	expect_kr(kr, KERN_SUCCESS, "construct plain");
	kr = mach_port_destruct(self, p2, 0, 0);
	expect_kr(kr, KERN_SUCCESS, "destruct unguarded (any guard)");

	/* guard, unguard, and asserting the guard (libxpc's listeners) */
	kr = mach_port_allocate(self, MACH_PORT_RIGHT_RECEIVE, &p2);
	expect_kr(kr, KERN_SUCCESS, "allocate a port to guard");
	kr = assert_attributes(self, p2, MACH_PORT_GUARD_INFO_FLAVOR, guard, 2);
	expect_kr(kr, KERN_INVALID_ARGUMENT, "assert the guard of an unguarded "
	    "port");
	kr = mach_port_guard(self, p2, guard, TRUE);
	expect_kr(kr, KERN_SUCCESS, "guard, strict");
	kr = mach_port_guard(self, p2, guard, TRUE);
	expect_kr(kr, KERN_INVALID_ARGUMENT, "guard again");
	kr = mach_port_get_context(self, p2, &ctx);
	expect(kr == KERN_SUCCESS && ctx == 0, "strict guard: context reads 0");
	kr = assert_attributes(self, p2, MACH_PORT_GUARD_INFO_FLAVOR, guard, 2);
	expect_kr(kr, KERN_SUCCESS, "assert the strict guard");
	kr = assert_attributes(self, p2, MACH_PORT_GUARD_INFO_FLAVOR,
	    guard + 1, 2);
	expect_kr(kr, KERN_INVALID_ARGUMENT, "assert a wrong guard");
	kr = assert_attributes(self, p2, MACH_PORT_GUARD_INFO_FLAVOR, guard, 1);
	expect_kr(kr, KERN_FAILURE, "assert with a short info");
	kr = assert_attributes(self, p2, 1, guard, 2);
	expect_kr(kr, KERN_INVALID_ARGUMENT, "assert another flavor");
	kr = mach_port_unguard(self, p2, guard + 1);
	expect_kr(kr, KERN_INVALID_ARGUMENT, "unguard with a wrong guard");
	kr = mach_port_unguard(self, p2, guard);
	expect_kr(kr, KERN_SUCCESS, "unguard");
	kr = mach_port_unguard(self, p2, guard);
	expect_kr(kr, KERN_INVALID_ARGUMENT, "unguard again");
	kr = mach_port_guard(self, p2, guard, FALSE);
	expect_kr(kr, KERN_SUCCESS, "guard, not strict");
	kr = mach_port_get_context(self, p2, &ctx);
	expect(kr == KERN_SUCCESS && ctx == guard,
	    "non-strict guard: context reads the guard");
	kr = assert_attributes(self, p2, MACH_PORT_GUARD_INFO_FLAVOR, guard, 2);
	expect_kr(kr, KERN_INVALID_ARGUMENT, "assert a non-strict guard");
	kr = mach_port_destruct(self, p2, 0, guard);
	expect_kr(kr, KERN_SUCCESS, "destruct the guarded port");

	/* is_connection_for_service: a service port has nothing to check */
	{
		mach_port_t svc, plain, conn;
		uint64_t policy = 99;

		memset(&opts, 0, sizeof(opts));
		opts.flags = MPO_SERVICE_PORT | MPO_INSERT_SEND_RIGHT;
		kr = mach_port_construct(self, &opts, 0, &svc);
		if (kr == KERN_SUCCESS)
			kr = mach_port_allocate(self, MACH_PORT_RIGHT_RECEIVE,
			    &conn);
		if (kr == KERN_SUCCESS)
			kr = mach_port_allocate(self, MACH_PORT_RIGHT_RECEIVE,
			    &plain);
		expect_kr(kr, KERN_SUCCESS, "a service port, a connection, "
		    "a plain port");
		kr = is_connection_for_service(self, conn, svc, &policy);
		expect(kr == KERN_SUCCESS && policy == 0,
		    "is_connection_for_service: a service port, policy 0");
		kr = is_connection_for_service(self, conn, plain, NULL);
		expect_kr(kr, KERN_INVALID_CAPABILITY,
		    "is_connection_for_service: not a service port");
		kr = is_connection_for_service(self, conn, MACH_PORT_NULL, NULL);
		expect_kr(kr, KERN_INVALID_NAME,
		    "is_connection_for_service: a null name");
		(void)mach_port_destruct(self, svc, -1, 0);
		(void)mach_port_mod_refs(self, conn, MACH_PORT_RIGHT_RECEIVE,
		    -1);
		(void)mach_port_mod_refs(self, plain, MACH_PORT_RIGHT_RECEIVE,
		    -1);
	}

	/* launchd's service ports come back guarded; others don't */
	pd_round_trip(MPO_SERVICE_PORT, KERN_SUCCESS,
	    "a service port is guarded again when it comes back");
	pd_round_trip(0, KERN_INVALID_ARGUMENT,
	    "a plain port stays unguarded when it comes back");

	/*
	 * A set too big for get_set_status's first buffer (one 16 KiB page =
	 * 4096 names): the retry translated the set again with its out pointer
	 * still holding the set, so it was never locked, then unlocked.
	 */
	{
		enum { NBIG = 5000 };
		static mach_port_t big[NBIG];
		mach_port_name_array_t members;
		mach_msg_type_number_t n = 0;
		int i, ok = 1;

		kr = mach_port_allocate(self, MACH_PORT_RIGHT_PORT_SET, &setA);
		for (i = 0; i < NBIG && ok; i++)
			ok = mach_port_allocate(self, MACH_PORT_RIGHT_RECEIVE,
			    &big[i]) == KERN_SUCCESS &&
			    mach_port_insert_member(self, big[i], setA) ==
			    KERN_SUCCESS;
		expect(kr == KERN_SUCCESS && ok, "5000 ports into one set");
		kr = mach_port_get_set_status(self, setA, &members, &n);
		expect(kr == KERN_SUCCESS && n == NBIG,
		    "get_set_status of 5000 members (the retry)");
		if (kr == KERN_SUCCESS)
			vm_deallocate(self, (vm_address_t)members,
			    n * sizeof(*members));
		for (i = 0; i < NBIG; i++)
			if (big[i] != MACH_PORT_NULL)
				mach_port_mod_refs(self, big[i],
				    MACH_PORT_RIGHT_RECEIVE, -1);
		mach_port_mod_refs(self, setA, MACH_PORT_RIGHT_PORT_SET, -1);
	}

	/*
	 * host_get/set_atm_diagnostic_flag (mach_host 226, 225), by hand:
	 * reading works for anyone; setting needs root.
	 */
	{
		uint32_t flag = 0xdead;

		kr = atm_flag(226, 0, &flag);
		expect(kr == KERN_SUCCESS && flag != 0xdead,
		    "host_get_atm_diagnostic_flag");
		kr = atm_flag(225, flag, NULL);
		expect(geteuid() == 0 ? kr == KERN_SUCCESS :
		    kr == KERN_NO_ACCESS,
		    "host_set_atm_diagnostic_flag: root only");
	}

	/*
	 * The null and dead names, as xnu answers for them: WebKit asks
	 * get_refs about each port a message brings, and crashed for one that
	 * had died (Safari's GPU process, 2027-01-01).
	 */
	{
		static const mach_port_name_t names[] = { MACH_PORT_NULL,
		    MACH_PORT_DEAD };
		mach_port_urefs_t refs;
		char buf[96];
		int i;

		for (i = 0; i < 2; i++) {
			refs = 99;
			kr = mach_port_get_refs(self, names[i],
			    MACH_PORT_RIGHT_SEND, &refs);
			snprintf(buf, sizeof(buf), "get_refs(%#x, SEND): 1 "
			    "(0x%x, %u)", names[i], kr, refs);
			expect(kr == KERN_SUCCESS && refs == 1, buf);
			refs = 99;
			kr = mach_port_get_refs(self, names[i],
			    MACH_PORT_RIGHT_SEND_ONCE, &refs);
			snprintf(buf, sizeof(buf), "get_refs(%#x, SEND_ONCE): "
			    "1 (0x%x, %u)", names[i], kr, refs);
			expect(kr == KERN_SUCCESS && refs == 1, buf);
			snprintf(buf, sizeof(buf), "get_refs(%#x, DEAD_NAME): "
			    "no such name", names[i]);
			expect_kr(mach_port_get_refs(self, names[i],
			    MACH_PORT_RIGHT_DEAD_NAME, &refs),
			    KERN_INVALID_NAME, buf);
			snprintf(buf, sizeof(buf), "deallocate(%#x)", names[i]);
			expect_kr(mach_port_deallocate(self, names[i]),
			    KERN_SUCCESS, buf);
			snprintf(buf, sizeof(buf), "destroy(%#x)", names[i]);
			expect_kr(mach_port_destroy(self, names[i]),
			    KERN_SUCCESS, buf);
		}
		expect_kr(mach_port_type(self, MACH_PORT_NULL, &type),
		    KERN_INVALID_NAME, "type of the null name");
		type = 0;
		kr = mach_port_type(self, MACH_PORT_DEAD, &type);
		expect(kr == KERN_SUCCESS && type == MACH_PORT_TYPE_DEAD_NAME,
		    "type of the dead name: DEAD_NAME");
	}

	/* gethostuuid */
	memset(u, 0, sizeof(u));
	memset(zero, 0, sizeof(zero));
	expect(gethostuuid(u, &ts) == 0 && memcmp(u, zero, sizeof(u)) != 0,
	    "gethostuuid: a non-zero UUID");
	{
		uuid_string_t s;
		uuid_unparse_lower(u, s);
		printf("  host uuid %s\n", s);
	}

	printf("porttest: %d/%d passed\n", passed, passed + failed);
	return (failed != 0);
}
