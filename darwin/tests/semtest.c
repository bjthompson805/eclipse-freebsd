/*
 * Mach semaphores and clock services under darwin.ko + mach.ko, checked
 * against xnu's behavior (osfmk/kern/sync_sema.c, clock_oldops.c).
 * Single-threaded: blocking waits are exercised only through timeouts.
 * Build: see semtest.sh.
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <sys/sysctl.h>
#include <mach/mach.h>
#include <mach/clock.h>
#include <mach/mach_time.h>

static int fails, checks;

#define CHECK(cond, ...) do {						\
	checks++;							\
	if (cond)							\
		printf("ok   ");					\
	else {								\
		printf("FAIL ");					\
		fails++;						\
	}								\
	printf(__VA_ARGS__);						\
	printf("\n");							\
} while (0)

static unsigned
nsemaphores(void)
{
	unsigned n = 0;
	size_t len = sizeof(n);

	if (sysctlbyname("mach.semaphores", &n, &len, NULL, 0) != 0)
		return (~0u);
	return (n);
}

static uint64_t
now_ns(void)
{
	mach_timebase_info_data_t tb;

	mach_timebase_info(&tb);
	return (mach_absolute_time() * tb.numer / tb.denom);
}

int
main(void)
{
	mach_port_t self = mach_task_self();
	semaphore_t s, s2;
	mach_timespec_t zero = { 0, 0 }, ms50 = { 0, 50000000 };
	mach_timespec_t bad = { 0, 1000000000 };
	clock_serv_t sysclk, calclk;
	mach_timespec_t mt;
	struct timespec ts, rq = { 0, 100000000 };
	int attr;
	mach_msg_type_number_t cnt;
	kern_return_t kr;
	unsigned n0;
	uint64_t t0, dt;

	n0 = nsemaphores();
	CHECK(n0 != ~0u, "sysctl mach.semaphores = %u", n0);

	kr = semaphore_create(self, &s, SYNC_POLICY_FIFO, 0);
	CHECK(kr == KERN_SUCCESS && MACH_PORT_VALID(s),
	    "semaphore_create -> %d, port 0x%x", kr, s);
	CHECK(nsemaphores() == n0 + 1, "one more semaphore (%u)",
	    nsemaphores());
	kr = semaphore_create(self, &s2, 99, 0);
	CHECK(kr == KERN_INVALID_ARGUMENT, "bad policy -> %d", kr);
	kr = semaphore_create(self, &s2, SYNC_POLICY_FIFO, -1);
	CHECK(kr == KERN_INVALID_ARGUMENT, "negative value -> %d", kr);

	kr = semaphore_timedwait(s, zero);
	CHECK(kr == KERN_OPERATION_TIMED_OUT, "timedwait {0,0}, count 0 -> %d",
	    kr);
	t0 = now_ns();
	kr = semaphore_timedwait(s, ms50);
	dt = now_ns() - t0;
	CHECK(kr == KERN_OPERATION_TIMED_OUT && dt >= 50000000 &&
	    dt < 200000000, "timedwait 50 ms -> %d after %llu us", kr,
	    (unsigned long long)dt / 1000);
	kr = semaphore_timedwait(s, bad);
	CHECK(kr == KERN_INVALID_VALUE, "timedwait nsec 1e9 -> %d", kr);

	kr = semaphore_signal(s);
	CHECK(kr == KERN_SUCCESS, "signal, no waiter -> %d", kr);
	kr = semaphore_wait(s);
	CHECK(kr == KERN_SUCCESS, "wait takes the post -> %d", kr);
	kr = semaphore_timedwait(s, zero);
	CHECK(kr == KERN_OPERATION_TIMED_OUT, "count back to 0 -> %d", kr);

	semaphore_signal(s);
	semaphore_signal(s);
	kr = semaphore_wait(s);
	CHECK(kr == KERN_SUCCESS, "first of two posts -> %d", kr);
	kr = semaphore_timedwait(s, zero);
	CHECK(kr == KERN_SUCCESS, "second of two posts -> %d", kr);
	kr = semaphore_timedwait(s, zero);
	CHECK(kr == KERN_OPERATION_TIMED_OUT, "no third -> %d", kr);

	kr = semaphore_signal_all(s);
	CHECK(kr == KERN_SUCCESS, "signal_all, no waiter -> %d", kr);
	kr = semaphore_timedwait(s, zero);
	CHECK(kr == KERN_OPERATION_TIMED_OUT, "signal_all doesn't post -> %d",
	    kr);
	kr = semaphore_signal_thread(s, MACH_PORT_NULL);
	CHECK(kr == KERN_NOT_WAITING, "signal_thread(any), none -> %d", kr);
	kr = semaphore_signal_thread(s, mach_thread_self());
	CHECK(kr == KERN_NOT_WAITING, "signal_thread(self), not waiting -> %d",
	    kr);

	kr = semaphore_create(self, &s2, SYNC_POLICY_LIFO, 0);
	CHECK(kr == KERN_SUCCESS, "second semaphore (LIFO) -> %d", kr);
	kr = semaphore_timedwait_signal(s, s2, zero);
	CHECK(kr == KERN_OPERATION_TIMED_OUT, "timedwait_signal {0,0} -> %d",
	    kr);
	kr = semaphore_timedwait(s2, zero);
	CHECK(kr == KERN_SUCCESS, "... still posted the other -> %d", kr);
	semaphore_signal(s);
	kr = semaphore_wait_signal(s, s2);
	CHECK(kr == KERN_SUCCESS, "wait_signal, posted -> %d", kr);
	kr = semaphore_timedwait(s2, zero);
	CHECK(kr == KERN_SUCCESS, "... and posted the other -> %d", kr);

	kr = semaphore_wait(0x1234567);
	CHECK(kr == KERN_INVALID_NAME, "wait on a bad name -> %d", kr);
	kr = semaphore_wait(self);
	CHECK(kr == KERN_INVALID_CAPABILITY, "wait on the task port -> %d", kr);
	kr = semaphore_signal(MACH_PORT_NULL);
	CHECK(kr == KERN_INVALID_NAME, "signal MACH_PORT_NULL -> %d", kr);

	kr = semaphore_destroy(self, s2);
	CHECK(kr == KERN_SUCCESS, "destroy -> %d", kr);
	CHECK(nsemaphores() == n0 + 1, "destroyed one freed (%u)",
	    nsemaphores());
	kr = semaphore_wait(s2);
	CHECK(kr == KERN_INVALID_NAME, "its name went with destroy -> %d", kr);
	kr = mach_port_deallocate(self, s);
	CHECK(kr == KERN_SUCCESS, "deallocate the last send right -> %d", kr);
	CHECK(nsemaphores() == n0, "no senders freed the other (%u)",
	    nsemaphores());

	kr = host_get_clock_service(mach_host_self(), SYSTEM_CLOCK, &sysclk);
	CHECK(kr == KERN_SUCCESS, "host_get_clock_service SYSTEM -> %d", kr);
	kr = host_get_clock_service(mach_host_self(), CALENDAR_CLOCK, &calclk);
	CHECK(kr == KERN_SUCCESS, "host_get_clock_service CALENDAR -> %d", kr);
	kr = host_get_clock_service(mach_host_self(), 2, &s2);
	CHECK(kr == KERN_INVALID_ARGUMENT, "clock 2 -> %d", kr);
	t0 = now_ns();
	kr = clock_get_time(sysclk, &mt);
	dt = (uint64_t)mt.tv_sec * 1000000000 + mt.tv_nsec;
	CHECK(kr == KERN_SUCCESS && dt >= t0 && dt - t0 < 10000000,
	    "SYSTEM clock %u.%09d tracks mach_absolute_time", mt.tv_sec,
	    mt.tv_nsec);
	kr = clock_get_time(calclk, &mt);
	CHECK(kr == KERN_SUCCESS && mt.tv_sec >= time(NULL) - 1 &&
	    mt.tv_sec <= time(NULL), "CALENDAR clock %u = time()", mt.tv_sec);
	cnt = 1;
	kr = clock_get_attributes(sysclk, CLOCK_GET_TIME_RES, &attr, &cnt);
	CHECK(kr == KERN_SUCCESS && attr == 10000000,
	    "CLOCK_GET_TIME_RES -> %d, %d ns", kr, attr);
	cnt = 1;
	kr = clock_get_attributes(calclk, CLOCK_ALARM_MAXRES, &attr, &cnt);
	CHECK(kr == KERN_SUCCESS && attr == 0, "calendar alarm res -> %d, %d",
	    kr, attr);

	t0 = now_ns();
	CHECK(nanosleep(&rq, NULL) == 0, "nanosleep 100 ms (__semwait_signal)");
	dt = now_ns() - t0;
	CHECK(dt >= 100000000 && dt < 300000000, "... took %llu us",
	    (unsigned long long)dt / 1000);
	rq.tv_nsec = 1000000000;
	CHECK(nanosleep(&rq, NULL) == -1 && errno == EINVAL,
	    "nanosleep nsec 1e9 -> EINVAL");

	printf("%d of %d checks passed\n", checks - fails, checks);
	return (fails != 0);
}
