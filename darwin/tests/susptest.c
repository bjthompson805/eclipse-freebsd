/*
 * susptest: thread_suspend() returns when the thread has stopped, as xnu's
 * does (thread_wait()).  Threads count in user space without a pause; the
 * main thread suspends one, and its count must stand still from then until
 * thread_resume(), and go on afterwards.  Others sleep, or make system calls,
 * and two threads suspend the same one.
 *
 * WebKit's allocator depends on it: its scavenger suspends a thread and then
 * takes the free slots of its cache back.  While the thread still ran, it
 * allocated from them, and freeing that trapped ("Alloc bit not set").
 * Build: sh semtest.sh susptest; run in the Apple jail.  Exits with 1 when
 * something is wrong.
 */
#include <mach/mach.h>
#include <mach/mach_time.h>

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

#define	ROUNDS	2000
#define	THREADS	3

static volatile uint64_t count[THREADS];
static volatile int stop;
static int failed;

static void
result(const char *what, int bad, int of)
{

	printf("%s: %s: %d of %d wrong\n", bad == 0 ? "ok" : "FAILED", what,
	    bad, of);
	fflush(stdout);
	failed += bad != 0;
}

static void *
counts(void *arg)
{
	volatile uint64_t *c = arg;

	while (!stop)
		(*c)++;
	return (NULL);
}

static void *
calls(void *arg)
{
	volatile uint64_t *c = arg;

	while (!stop) {
		(void)getppid();
		(*c)++;
	}
	return (NULL);
}

static void *
sleeps(void *arg)
{
	volatile uint64_t *c = arg;

	while (!stop) {
		usleep(300);
		(*c)++;
	}
	return (NULL);
}

static uint64_t
ns(void)
{
	static mach_timebase_info_data_t tb;

	if (tb.denom == 0)
		mach_timebase_info(&tb);
	return (mach_absolute_time() * tb.numer / tb.denom);
}

static void
spin(uint64_t t)
{
	uint64_t end = ns() + t;

	while (ns() < end)
		;
}

static void
check(const char *what, void *(*fn)(void *), int i)
{
	pthread_t t;
	thread_act_t act;
	uint64_t a, t0, took, all = 0, most = 0;
	int bad = 0, dead = 0, err = 0, n, w;
	char name[64];

	pthread_create(&t, NULL, fn, (void *)&count[i]);
	act = pthread_mach_thread_np(t);
	while (count[i] == 0)
		usleep(100);
	for (n = 0; n < ROUNDS; n++) {
		t0 = ns();
		err += thread_suspend(act) != KERN_SUCCESS;
		took = ns() - t0;
		a = count[i];
		all += took;
		most = took > most ? took : most;
		spin(n % 20 == 0 ? 2000000 : 20000);
		bad += count[i] != a;
		err += thread_resume(act) != KERN_SUCCESS;
		for (w = 0; count[i] == a && w < 20000; w++)
			usleep(50);
		dead += count[i] == a;
	}
	stop = 1;
	pthread_join(t, NULL);
	stop = 0;
	snprintf(name, sizeof(name), "a thread that %s stops", what);
	result(name, bad, ROUNDS);
	snprintf(name, sizeof(name), "a thread that %s goes on", what);
	result(name, dead + err, ROUNDS);
	printf("    thread_suspend: %.1f us, at most %.1f\n",
	    all / 1e3 / ROUNDS, most / 1e3);
}

/* Two suspend the same thread, which stands still for both. */
static thread_act_t third;

static void *
both(void *arg)
{
	intptr_t bad = 0;
	uint64_t a;
	int n;

	(void)arg;
	for (n = 0; n < ROUNDS; n++) {
		if (thread_suspend(third) != KERN_SUCCESS)
			bad++;
		a = count[0];
		spin(5000);
		bad += count[0] != a;
		if (thread_resume(third) != KERN_SUCCESS)
			bad++;
	}
	return ((void *)bad);
}

int
main(void)
{
	pthread_t t[2], c;
	void *bad;
	uint64_t a;
	int i, n = 0;

	check("counts", counts, 0);
	check("makes system calls", calls, 1);
	check("sleeps", sleeps, 2);

	pthread_create(&c, NULL, counts, (void *)&count[0]);
	third = pthread_mach_thread_np(c);
	for (i = 0; i < 2; i++)
		pthread_create(&t[i], NULL, both, NULL);
	for (i = 0; i < 2; i++) {
		pthread_join(t[i], &bad);
		n += (int)(intptr_t)bad;
	}
	result("two suspend the same thread", n, 2 * ROUNDS);
	a = count[0];
	usleep(20000);
	result("it goes on afterwards", count[0] == a, 1);
	return (failed != 0);
}
