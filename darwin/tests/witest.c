/*
 * witest: work_interval_ctl (Darwin syscall 499, mach.ko's
 * mach_work_interval.c) as libsystem_kernel's work_interval_* calls use
 * it: CREATE2 of a plain and of a joinable interval (an ID; a port for the
 * joinable one), GET_FLAGS, SET_NAME, SET_WORKLOAD_ID, JOIN and leaving,
 * NOTIFY, DESTROY, the deprecated CREATE, and bad arguments.
 * Build: semtest.sh witest.
 */
#include <mach/mach.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define	OP_CREATE		1
#define	OP_DESTROY		2
#define	OP_NOTIFY		3
#define	OP_CREATE2		4
#define	OP_JOIN			5
#define	OP_GET_FLAGS		9
#define	OP_SET_NAME		10
#define	OP_SET_WORKLOAD_ID	11
#define	FLAG_JOINABLE		0x1
#define	FLAG_GROUP		0x2
#define	TYPE_CA_RENDER_SERVER	(0x2u << 28)

struct create_params {
	uint64_t	wicp_id;
	mach_port_name_t wicp_port;
	uint32_t	wicp_create_flags;
};

struct notification {
	uint64_t	start, finish, deadline, next_start;
	uint32_t	notify_flags, create_flags;
};

struct workload_id_params {
	uint32_t	wlidp_flags;
	uint32_t	wlidp_wicreate_flags;
	uint64_t	wlidp_name;
	uint64_t	wlidp_syscall_mask[2];
};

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

static int
wictl(uint32_t op, uint64_t id, void *arg, size_t len)
{

	return (syscall(499, op, id, arg, len));
}

int
main(void)
{
	struct create_params cp, jp, fp;
	struct notification n;
	struct workload_id_params wl;
	char name[32] = "witest";
	uint64_t first;

	setvbuf(stdout, NULL, _IONBF, 0);
	memset(&cp, 0, sizeof(cp));
	cp.wicp_create_flags = TYPE_CA_RENDER_SERVER;
	expect(wictl(OP_CREATE2, 0, &cp, sizeof(cp)) == 0 && cp.wicp_id != 0 &&
	    cp.wicp_port == MACH_PORT_NULL,
	    "CREATE2: an ID, no port for a plain interval");
	first = cp.wicp_id;

	memset(&jp, 0, sizeof(jp));
	jp.wicp_create_flags = TYPE_CA_RENDER_SERVER | FLAG_GROUP;
	expect(wictl(OP_CREATE2, 0, &jp, sizeof(jp)) == 0 &&
	    jp.wicp_id > first && MACH_PORT_VALID(jp.wicp_port) &&
	    (jp.wicp_create_flags & FLAG_JOINABLE),
	    "CREATE2 of a group: a new ID and a port, joinable");
	memset(&fp, 0, sizeof(fp));
	expect(wictl(OP_GET_FLAGS, jp.wicp_port, &fp, sizeof(fp)) == 0 &&
	    fp.wicp_create_flags == jp.wicp_create_flags &&
	    fp.wicp_port == jp.wicp_port, "GET_FLAGS from its port");
	expect(wictl(OP_SET_NAME, jp.wicp_port, name, sizeof(name)) == 0,
	    "SET_NAME");
	memset(&wl, 0, sizeof(wl));
	wl.wlidp_name = (uintptr_t)"com.apple.witest";
	expect(wictl(OP_SET_WORKLOAD_ID, jp.wicp_port, &wl, sizeof(wl)) == 0 &&
	    wl.wlidp_syscall_mask[0] == ~0ULL, "SET_WORKLOAD_ID");
	expect(wictl(OP_JOIN, jp.wicp_port, NULL, 0) == 0 &&
	    wictl(OP_JOIN, 0, NULL, 0) == 0, "JOIN it, and leave");
	expect(wictl(OP_JOIN, 0x12345, NULL, 0) == -1 && errno == EINVAL,
	    "JOIN of a name that isn't one: EINVAL");
	expect(wictl(OP_GET_FLAGS, mach_task_self(), &fp, sizeof(fp)) == -1 &&
	    errno == EINVAL, "GET_FLAGS of another kind of port: EINVAL");

	memset(&n, 0, sizeof(n));
	expect(wictl(OP_NOTIFY, first, &n, sizeof(n)) == 0, "NOTIFY");
	expect(wictl(OP_NOTIFY, 0, &n, sizeof(n)) == -1 && errno == EINVAL,
	    "NOTIFY without an ID: EINVAL");
	expect(wictl(OP_DESTROY, first, NULL, 0) == 0, "DESTROY");
	expect(wictl(OP_CREATE, 0, &cp, sizeof(cp)) == -1 && errno == ENOTSUP,
	    "the deprecated CREATE: ENOTSUP");
	expect(wictl(OP_CREATE2, 1, &cp, sizeof(cp)) == -1 && errno == EINVAL,
	    "CREATE2 with an ID: EINVAL");
	expect(mach_port_deallocate(mach_task_self(), jp.wicp_port) ==
	    KERN_SUCCESS && wictl(OP_GET_FLAGS, jp.wicp_port, &fp,
	    sizeof(fp)) == -1, "its port goes with its last right");

	printf("witest: %d/%d passed\n", passed, passed + failed);
	return (failed != 0);
}
