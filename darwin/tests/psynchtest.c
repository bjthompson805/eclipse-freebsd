/*
 * Contended pthread mutexes, condition variables and rwlocks (Darwin's
 * psynch syscalls) under darwin.ko.  Build: semtest.sh psynchtest.
 */
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <mach/mach_time.h>

/* libpthread's pthread.h (newer than the SDK's) */
#define	PTHREAD_MUTEX_POLICY_FAIRSHARE_NP	1
#define	PTHREAD_MUTEX_POLICY_FIRSTFIT_NP	3
int pthread_mutexattr_setpolicy_np(pthread_mutexattr_t *, int);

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

#define	NTHR	8
#define	NITER	20000

static pthread_mutex_t mtx;
static volatile long counter;

static void *
hammer(void *arg)
{
	for (int i = 0; i < NITER; i++) {
		pthread_mutex_lock(&mtx);
		counter++;
		pthread_mutex_unlock(&mtx);
	}
	return (NULL);
}

static long
contend(int policy)
{
	pthread_mutexattr_t ma;
	pthread_t t[NTHR];

	pthread_mutexattr_init(&ma);
	pthread_mutexattr_setpolicy_np(&ma, policy);
	pthread_mutex_init(&mtx, &ma);
	counter = 0;
	for (int i = 0; i < NTHR; i++)
		pthread_create(&t[i], NULL, hammer, NULL);
	for (int i = 0; i < NTHR; i++)
		pthread_join(t[i], NULL);
	pthread_mutex_destroy(&mtx);
	return (counter);
}

/* producer / consumer */
#define	NITEMS	20000
static pthread_mutex_t qm = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t qnonempty = PTHREAD_COND_INITIALIZER;
static pthread_cond_t qnonfull = PTHREAD_COND_INITIALIZER;
static int qlen, produced, consumed;
static long qsum;

static void *
producer(void *arg)
{
	for (int i = 1; i <= NITEMS / 2; i++) {
		pthread_mutex_lock(&qm);
		while (qlen >= 4)
			pthread_cond_wait(&qnonfull, &qm);
		qlen++;
		produced++;
		qsum += i;
		pthread_cond_signal(&qnonempty);
		pthread_mutex_unlock(&qm);
	}
	return (NULL);
}

static void *
consumer(void *arg)
{
	for (;;) {
		pthread_mutex_lock(&qm);
		while (qlen == 0 && consumed < NITEMS)
			pthread_cond_wait(&qnonempty, &qm);
		if (consumed >= NITEMS) {
			pthread_cond_broadcast(&qnonempty);
			pthread_mutex_unlock(&qm);
			return (NULL);
		}
		qlen--;
		consumed++;
		pthread_cond_signal(&qnonfull);
		if (consumed == NITEMS)
			pthread_cond_broadcast(&qnonempty);
		pthread_mutex_unlock(&qm);
	}
}

/* broadcast */
static pthread_mutex_t bm = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t bc = PTHREAD_COND_INITIALIZER;
static int go, waiting, released;

static void *
bwaiter(void *arg)
{
	pthread_mutex_lock(&bm);
	waiting++;
	while (!go)
		pthread_cond_wait(&bc, &bm);
	released++;
	pthread_mutex_unlock(&bm);
	return (NULL);
}

/* rwlock */
static pthread_rwlock_t rw = PTHREAD_RWLOCK_INITIALIZER;
static volatile int readers, writers, rw_bad;
static volatile long rw_value;

static void *
rwworker(void *arg)
{
	int writer = (int)(long)arg;

	for (int i = 0; i < 5000; i++) {
		if (writer) {
			pthread_rwlock_wrlock(&rw);
			if (__atomic_add_fetch(&writers, 1, __ATOMIC_SEQ_CST) != 1 ||
			    readers != 0)
				rw_bad++;
			rw_value++;
			__atomic_sub_fetch(&writers, 1, __ATOMIC_SEQ_CST);
			pthread_rwlock_unlock(&rw);
		} else {
			pthread_rwlock_rdlock(&rw);
			__atomic_add_fetch(&readers, 1, __ATOMIC_SEQ_CST);
			if (writers != 0)
				rw_bad++;
			__atomic_sub_fetch(&readers, 1, __ATOMIC_SEQ_CST);
			pthread_rwlock_unlock(&rw);
		}
	}
	return (NULL);
}

/* cancellation in pthread_cond_wait */
static pthread_mutex_t cm = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cc = PTHREAD_COND_INITIALIZER;

static void
unlock_cm(void *arg)
{
	pthread_mutex_unlock(&cm);
}

static void *
cancel_waiter(void *arg)
{
	pthread_mutex_lock(&cm);
	pthread_cleanup_push(unlock_cm, NULL);
	for (;;)
		pthread_cond_wait(&cc, &cm);
	pthread_cleanup_pop(1);
	return (NULL);
}

int
main(void)
{
	pthread_t t[NTHR];
	struct timespec ts;
	void *rv;
	uint64_t t0;
	long n;
	int i, error;

	n = contend(PTHREAD_MUTEX_POLICY_FIRSTFIT_NP);
	CHECK(n == (long)NTHR * NITER, "firstfit mutex: %d x %d -> %ld",
	    NTHR, NITER, n);
	n = contend(PTHREAD_MUTEX_POLICY_FAIRSHARE_NP);
	CHECK(n == (long)NTHR * NITER, "fairshare mutex: %d x %d -> %ld",
	    NTHR, NITER, n);

	for (i = 0; i < 2; i++)
		pthread_create(&t[i], NULL, producer, NULL);
	for (i = 2; i < 5; i++)
		pthread_create(&t[i], NULL, consumer, NULL);
	for (i = 0; i < 5; i++)
		pthread_join(t[i], NULL);
	CHECK(produced == NITEMS && consumed == NITEMS && qlen == 0,
	    "condvar queue: %d produced, %d consumed (2 producers, 3 "
	    "consumers, depth 4)", produced, consumed);

	for (i = 0; i < NTHR; i++)
		pthread_create(&t[i], NULL, bwaiter, NULL);
	for (;;) {
		pthread_mutex_lock(&bm);
		n = waiting;
		pthread_mutex_unlock(&bm);
		if (n == NTHR)
			break;
		usleep(1000);
	}
	usleep(20000);
	pthread_mutex_lock(&bm);
	go = 1;
	pthread_cond_broadcast(&bc);
	pthread_mutex_unlock(&bm);
	for (i = 0; i < NTHR; i++)
		pthread_join(t[i], NULL);
	CHECK(released == NTHR, "cond_broadcast released %d of %d", released,
	    NTHR);

	pthread_mutex_lock(&bm);
	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_nsec += 50000000;
	if (ts.tv_nsec >= 1000000000) {
		ts.tv_sec++;
		ts.tv_nsec -= 1000000000;
	}
	t0 = now_ns();
	error = pthread_cond_timedwait(&bc, &bm, &ts);
	t0 = now_ns() - t0;
	pthread_mutex_unlock(&bm);
	CHECK(error == ETIMEDOUT && t0 >= 40000000 && t0 < 500000000,
	    "cond_timedwait 50 ms -> %d after %llu ms", error,
	    (unsigned long long)t0 / 1000000);

	for (i = 0; i < NTHR; i++)
		pthread_create(&t[i], NULL, rwworker, (void *)(long)(i < 2));
	for (i = 0; i < NTHR; i++)
		pthread_join(t[i], NULL);
	CHECK(rw_bad == 0 && rw_value == 2 * 5000,
	    "rwlock: 2 writers, 6 readers, %d overlaps, %ld writes", rw_bad,
	    rw_value);

	pthread_create(&t[0], NULL, cancel_waiter, NULL);
	usleep(50000);
	t0 = now_ns();
	pthread_cancel(t[0]);
	pthread_join(t[0], &rv);
	CHECK(rv == PTHREAD_CANCELED && pthread_mutex_trylock(&cm) == 0,
	    "cancel in cond_wait: %p after %llu ms, mutex released", rv,
	    (unsigned long long)(now_ns() - t0) / 1000000);

	printf("%d of %d checks passed\n", checks - fails, checks);
	return (fails != 0);
}
