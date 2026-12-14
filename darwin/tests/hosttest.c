/*
 * hosttest: mach.ko's hosts (kern/ipc_host.c): realhost for FreeBSD and
 * unjailed processes, and one host per jail.  Build: sh semtest.sh
 * hosttest.
 *
 *   hosttest            as a user, unjailed: mach_host_self() is the
 *                       unprivileged host port, and the bootstrap port
 *                       (Darling's launchd, through realhost's
 *                       HOST_BOOTSTRAP_PORT) is found
 *   hosttest jail       as root inside a jail: mach_host_self() is the
 *                       jail's host_priv; its HOST_BOOTSTRAP_PORT starts
 *                       empty (realhost's isn't seen); setting it works
 *                       and the task bootstrap fallback then finds it;
 *                       host exception ports can be set and read back
 *
 * hostjail.sh runs both, the second in a jail made for it.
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

/* mach.ko's slot (sys/mach/host_special_ports.h; Darling's launchd's too) */
#define	HOST_BOOTSTRAP_PORT_	(6 + HOST_MAX_SPECIAL_KERNEL_PORT)

int
main(int argc, char **argv)
{
	mach_port_t host = mach_host_self(), priv = MACH_PORT_NULL;
	mach_port_t boot = MACH_PORT_NULL, port, got = MACH_PORT_NULL;
	exception_mask_t masks[EXC_TYPES_COUNT];
	mach_msg_type_number_t n = EXC_TYPES_COUNT;
	exception_handler_t handlers[EXC_TYPES_COUNT];
	exception_behavior_t behaviors[EXC_TYPES_COUNT];
	thread_state_flavor_t flavors[EXC_TYPES_COUNT];
	kern_return_t kr;
	int jail = argc > 1 && strcmp(argv[1], "jail") == 0;

	expect(MACH_PORT_VALID(host), "mach_host_self()");
	/* host_priv only: HOST_PRIV_PORT through it succeeds */
	kr = host_get_special_port(host, 0, HOST_PRIV_PORT, &priv);

	if (!jail) {
		struct {
			mach_msg_header_t h;
			char body[256];
		} m;
		int i, ok = 0;

		expect(kr != KERN_SUCCESS,
		    "a user's host port is not host_priv");
		kr = task_get_special_port(mach_task_self(),
		    TASK_BOOTSTRAP_PORT, &boot);
		expect(kr == KERN_SUCCESS && MACH_PORT_VALID(boot),
		    "the bootstrap port (realhost's) is found");

		/*
		 * Calendar notifications, as xnu's host_notify.c: both
		 * flavors (libdispatch registers HOST_NOTIFY_CALENDAR_SET),
		 * a port any number of times, nothing sent until the clock
		 * is stepped; an unknown flavor refused (its send-once right
		 * then comes back as a send-once notification).
		 */
		mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
		    &port);
		for (i = 0; i < 100; i++)
			if (host_request_notification(host, i & 1, port) ==
			    KERN_SUCCESS)
				ok++;
		kr = mach_msg(&m.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
		    sizeof(m), port, 50, MACH_PORT_NULL);
		expect(ok == 100 && kr == MACH_RCV_TIMED_OUT,
		    "host_request_notification: CALENDAR_CHANGE and _SET, "
		    "100 times on one port, no message yet");
		kr = host_request_notification(host, 2, port);
		expect(kr == KERN_INVALID_ARGUMENT &&
		    mach_msg(&m.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
		    sizeof(m), port, 1000, MACH_PORT_NULL) == KERN_SUCCESS &&
		    m.h.msgh_id == MACH_NOTIFY_SEND_ONCE,
		    "an unknown flavor: refused, a send-once notification");
		mach_port_mod_refs(mach_task_self(), port,
		    MACH_PORT_RIGHT_RECEIVE, -1);
		goto out;
	}

	expect(kr == KERN_SUCCESS && MACH_PORT_VALID(priv),
	    "jailed root: mach_host_self() is host_priv");
	kr = host_get_special_port(host, 0, HOST_BOOTSTRAP_PORT_, &got);
	expect(kr == KERN_SUCCESS && got == MACH_PORT_NULL,
	    "the jail's HOST_BOOTSTRAP_PORT starts empty (realhost's unseen)");
	kr = task_get_special_port(mach_task_self(), TASK_BOOTSTRAP_PORT,
	    &boot);
	expect(kr == KERN_SUCCESS && boot == MACH_PORT_NULL,
	    "so no bootstrap fallback yet");

	mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port);
	mach_port_insert_right(mach_task_self(), port, port,
	    MACH_MSG_TYPE_MAKE_SEND);
	kr = host_set_special_port(host, HOST_BOOTSTRAP_PORT_, port);
	expect(kr == KERN_SUCCESS, "setting the jail's HOST_BOOTSTRAP_PORT");
	kr = host_get_special_port(host, 0, HOST_BOOTSTRAP_PORT_, &got);
	expect(kr == KERN_SUCCESS && got == port, "and reading it back");
	kr = task_get_special_port(mach_task_self(), TASK_BOOTSTRAP_PORT,
	    &boot);
	expect(kr == KERN_SUCCESS && boot == port,
	    "the task bootstrap fallback finds it");

	kr = host_get_exception_ports(host, EXC_MASK_ALL, masks, &n,
	    handlers, behaviors, flavors);
	expect(kr == KERN_SUCCESS, "host_get_exception_ports(host_priv)");
	kr = host_set_exception_ports(host, EXC_MASK_BAD_ACCESS, port,
	    EXCEPTION_DEFAULT, THREAD_STATE_NONE);
	expect(kr == KERN_SUCCESS, "host_set_exception_ports (the jail's)");
	n = EXC_TYPES_COUNT;
	kr = host_get_exception_ports(host, EXC_MASK_BAD_ACCESS, masks, &n,
	    handlers, behaviors, flavors);
	expect(kr == KERN_SUCCESS && n == 1 && handlers[0] == port,
	    "and reading it back");
	/* leave the jail's host as found */
	host_set_special_port(host, HOST_BOOTSTRAP_PORT_, MACH_PORT_NULL);
	host_set_exception_ports(host, EXC_MASK_BAD_ACCESS, MACH_PORT_NULL,
	    EXCEPTION_DEFAULT, THREAD_STATE_NONE);
out:
	printf("hosttest%s: %d/%d passed\n", jail ? " jail" : "", passed,
	    passed + failed);
	return (failed != 0);
}
