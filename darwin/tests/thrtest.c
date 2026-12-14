/*
 * Darwin threads under darwin.ko + mach.ko: bsdthread_create/terminate,
 * thread ports, __pthread_kill, ulock (os_unfair_lock, pthread_join) and
 * Mach semaphores across threads.  Build: semtest.sh thrtest.
 */
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <os/lock.h>

#pragma clang diagnostic ignored "-Wdeprecated-declarations"	/* syscall */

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
	fflush(stdout);							\
} while (0)

static uint64_t
now_ns(void)
{
	mach_timebase_info_data_t tb;

	mach_timebase_info(&tb);
	return (mach_absolute_time() * tb.numer / tb.denom);
}

static void *
ret_arg(void *arg)
{
	return ((char *)arg + 1);
}

static mach_port_t child_port;
static uint64_t child_tid;

static void *
whoami(void *arg)
{
	child_port = mach_thread_self();
	pthread_threadid_np(NULL, &child_tid);
	return (NULL);
}

#define	NTHR	8
#define	NITER	20000
static os_unfair_lock ulock = OS_UNFAIR_LOCK_INIT;
static volatile long counter;

static void *
hammer(void *arg)
{
	for (int i = 0; i < NITER; i++) {
		os_unfair_lock_lock(&ulock);
		counter++;
		os_unfair_lock_unlock(&ulock);
	}
	return (NULL);
}

static semaphore_t sem_a, sem_b;
static volatile kern_return_t waiter_kr = -1;

static void *
sem_waiter(void *arg)
{
	waiter_kr = semaphore_wait(sem_a);
	semaphore_signal(sem_b);
	return (NULL);
}

static volatile sig_atomic_t got_sig;
static pthread_t sig_target;
static volatile int sig_on_target;

static void
on_usr1(int sig)
{
	got_sig = sig;
	sig_on_target = pthread_equal(pthread_self(), sig_target);
}

static void *
sig_wait(void *arg)
{
	uint64_t t0 = now_ns();

	while (!got_sig && now_ns() - t0 < 2000000000ULL)
		usleep(1000);
	return (NULL);
}

static void *
sleeper(void *arg)
{
	sleep(10);			/* a cancellation point */
	return ((void *)3);		/* PTHREAD_CANCELED is 1 */
}

static volatile int disabled_ran;

static void *
disabled(void *arg)
{
	int old;

	pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &old);
	usleep(100000);			/* the cancel arrives meanwhile */
	disabled_ran = 1;
	pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, &old);
	pthread_testcancel();
	return ((void *)2);
}

int
main(void)
{
	pthread_t t, ts[NTHR];
	void *rv;
	int i, error;
	uint64_t t0;

	error = pthread_create(&t, NULL, ret_arg, (void *)0x1000);
	CHECK(error == 0, "pthread_create -> %d", error);
	error = pthread_join(t, &rv);
	CHECK(error == 0 && rv == (void *)0x1001,
	    "pthread_join -> %d, value %p", error, rv);

	pthread_create(&t, NULL, whoami, NULL);
	pthread_join(t, NULL);
	CHECK(MACH_PORT_VALID(child_port) && child_port != mach_thread_self(),
	    "thread port 0x%x (main 0x%x)", child_port, mach_thread_self());
	CHECK((child_port & 3) == 3, "port name ends in binary 11 (xnu)");
	CHECK(child_tid != 0, "pthread_threadid_np %llu",
	    (unsigned long long)child_tid);

	for (i = 0; i < NTHR; i++)
		pthread_create(&ts[i], NULL, hammer, NULL);
	for (i = 0; i < NTHR; i++)
		pthread_join(ts[i], NULL);
	CHECK(counter == (long)NTHR * NITER,
	    "os_unfair_lock: %d threads x %d -> %ld", NTHR, NITER, counter);

	semaphore_create(mach_task_self(), &sem_a, SYNC_POLICY_FIFO, 0);
	semaphore_create(mach_task_self(), &sem_b, SYNC_POLICY_FIFO, 0);
	pthread_create(&t, NULL, sem_waiter, NULL);
	usleep(50000);			/* let it block */
	CHECK(waiter_kr == -1, "waiter blocked on the semaphore");
	semaphore_signal(sem_a);
	t0 = now_ns();
	error = semaphore_wait(sem_b);
	CHECK(error == KERN_SUCCESS && waiter_kr == KERN_SUCCESS,
	    "woke the other thread (%d), it woke us after %llu us", waiter_kr,
	    (unsigned long long)(now_ns() - t0) / 1000);
	pthread_join(t, NULL);

	signal(SIGUSR1, on_usr1);
	pthread_create(&sig_target, NULL, sig_wait, NULL);
	error = pthread_kill(sig_target, SIGUSR1);
	pthread_join(sig_target, NULL);
	CHECK(error == 0 && got_sig == SIGUSR1 && sig_on_target,
	    "pthread_kill -> %d, handled on the target: %d", error,
	    sig_on_target);
	CHECK(pthread_kill(pthread_self(), 0) == 0, "pthread_kill(self, 0)");
	CHECK(pthread_kill(pthread_self(), 99) == EINVAL,
	    "pthread_kill(self, 99) -> EINVAL");

	pthread_create(&t, NULL, sleeper, NULL);
	usleep(50000);
	t0 = now_ns();
	error = pthread_cancel(t);
	pthread_join(t, &rv);
	CHECK(error == 0 && rv == PTHREAD_CANCELED,
	    "pthread_cancel of a thread in sleep(10): %p after %llu ms", rv,
	    (unsigned long long)(now_ns() - t0) / 1000000);
	pthread_create(&t, NULL, disabled, NULL);
	usleep(20000);
	pthread_cancel(t);
	pthread_join(t, &rv);
	CHECK(disabled_ran && rv == PTHREAD_CANCELED,
	    "cancel held while disabled, acted on at pthread_testcancel");

	/*
	 * bsdthread_ctl(WORKQ_ALLOW_KILL) from a thread that isn't a
	 * workqueue thread: 0, as xnu (abort() makes this call)
	 */
	CHECK(syscall(478, 0x1000, 1, 0, 0) == 0,
	    "WORKQ_ALLOW_KILL on the main thread -> 0");

	printf("%d of %d checks passed\n", checks - fails, checks);
	return (fails != 0);
}
