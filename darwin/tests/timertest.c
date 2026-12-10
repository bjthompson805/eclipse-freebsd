/*
 * timertest: Mach timer ports (mk_timer_create/arm/cancel/destroy), as
 * CFRunLoop uses them: the expire message arrives at the deadline, through
 * a port set too; cancel reports the deadline; destroy and process exit
 * with timers armed.
 */
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/mk_timer.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int passed, failed;
static mach_timebase_info_data_t tb;

static void
expect(int ok, const char *what)
{
	printf("%s: %s\n", ok ? "ok" : "FAIL", what);
	if (ok)
		passed++;
	else
		failed++;
}

static uint64_t
ms_to_abs(uint64_t ms)
{

	return (ms * 1000000 * tb.denom / tb.numer);
}

static uint64_t
abs_to_ms(uint64_t abs)
{

	return (abs * tb.numer / tb.denom / 1000000);
}

/* Receives one message within ms; its msgh_id, or -1. */
static int
receive(mach_port_t name, mach_msg_timeout_t ms)
{
	struct {
		mk_timer_expire_msg_t	msg;
		mach_msg_trailer_t	trailer;
	} r;

	memset(&r, 0, sizeof(r));
	if (mach_msg(&r.msg.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
	    sizeof(r), name, ms, MACH_PORT_NULL) != KERN_SUCCESS)
		return (-1);
	return (r.msg.header.msgh_id);
}

int
main(void)
{
	mach_port_t t, t2, set;
	uint64_t start, deadline, got, el;
	kern_return_t kr;
	char buf[128];
	int id;

	mach_timebase_info(&tb);

	t = mk_timer_create();
	expect(t != MACH_PORT_NULL, "mk_timer_create");

	/* expiry */
	start = mach_absolute_time();
	kr = mk_timer_arm(t, start + ms_to_abs(50));
	expect(kr == KERN_SUCCESS, "mk_timer_arm now + 50 ms");
	id = receive(t, 1000);
	el = abs_to_ms(mach_absolute_time() - start);
	snprintf(buf, sizeof(buf), "expire message (id %d) after %llu ms",
	    id, (unsigned long long)el);
	expect(id == 0 && el >= 49 && el < 500, buf);
	expect(receive(t, 100) == -1, "one message per arm");

	/* cancel */
	deadline = mach_absolute_time() + ms_to_abs(100);
	mk_timer_arm(t, deadline);
	got = 0;
	kr = mk_timer_cancel(t, &got);
	expect(kr == KERN_SUCCESS && got == deadline,
	    "mk_timer_cancel returns the armed deadline");
	expect(receive(t, 200) == -1, "cancelled: no message");
	got = 1;
	kr = mk_timer_cancel(t, &got);
	expect(kr == KERN_SUCCESS && got == 0, "cancel when not armed: 0");

	/* a deadline in the past fires at once */
	start = mach_absolute_time();
	mk_timer_arm(t, start - ms_to_abs(10));
	id = receive(t, 1000);
	el = abs_to_ms(mach_absolute_time() - start);
	snprintf(buf, sizeof(buf), "past deadline fires at once (%llu ms)",
	    (unsigned long long)el);
	expect(id == 0 && el < 50, buf);

	/* re-arm: later, then earlier */
	start = mach_absolute_time();
	mk_timer_arm(t, start + ms_to_abs(30));
	mk_timer_arm(t, start + ms_to_abs(150));
	id = receive(t, 1000);
	el = abs_to_ms(mach_absolute_time() - start);
	snprintf(buf, sizeof(buf), "re-armed later: fires at the new deadline "
	    "(%llu ms)", (unsigned long long)el);
	expect(id == 0 && el >= 149, buf);
	start = mach_absolute_time();
	mk_timer_arm(t, start + ms_to_abs(300));
	mk_timer_arm(t, start + ms_to_abs(40));
	id = receive(t, 1000);
	el = abs_to_ms(mach_absolute_time() - start);
	snprintf(buf, sizeof(buf), "re-armed earlier: fires at the new "
	    "deadline (%llu ms)", (unsigned long long)el);
	expect(id == 0 && el >= 39 && el < 250, buf);
	expect(receive(t, 400) == -1, "and only once");

	/* through a port set, as CFRunLoop's modes */
	mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_PORT_SET, &set);
	kr = mach_port_insert_member(mach_task_self(), t, set);
	expect(kr == KERN_SUCCESS, "timer port into a port set");
	mk_timer_arm(t, mach_absolute_time() + ms_to_abs(20));
	expect(receive(set, 1000) == 0, "expire message through the set");

	/* destroy */
	kr = mk_timer_destroy(t);
	expect(kr == KERN_SUCCESS, "mk_timer_destroy");
	kr = mk_timer_arm(t, mach_absolute_time());
	expect(kr != KERN_SUCCESS, "arm after destroy fails");
	t2 = mk_timer_create();
	mk_timer_arm(t2, mach_absolute_time() + ms_to_abs(30));
	kr = mk_timer_destroy(t2);
	expect(kr == KERN_SUCCESS, "destroy an armed timer");
	usleep(100000);
	expect(1, "no fault after an armed timer was destroyed");
	mach_port_mod_refs(mach_task_self(), set, MACH_PORT_RIGHT_PORT_SET, -1);

	/* not a timer */
	mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &t2);
	kr = mk_timer_arm(t2, mach_absolute_time());
	expect(kr == KERN_INVALID_ARGUMENT, "arm on a plain port: "
	    "KERN_INVALID_ARGUMENT");

	/* exit with timers armed: the kernel releases them */
	for (int i = 0; i < 4; i++)
		mk_timer_arm(mk_timer_create(),
		    mach_absolute_time() + ms_to_abs(20 + 10 * i));

	printf("timertest: %d/%d passed\n", passed, passed + failed);
	return (failed != 0);
}
