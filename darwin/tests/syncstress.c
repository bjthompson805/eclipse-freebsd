/*
 * syncstress: dispatch_sync and dispatch_async on the same serial queues from
 * many worker threads of different QoS, as macOS's corespotlightd does.  A
 * dispatch_sync that has to wait is a workloop's NOTE_WL_SYNC_WAIT
 * (darwin_kqwl.c); one that is let go early breaks the queue: two threads in
 * it at once, or libdispatch stops the process ("dispatch_sync called on
 * queue already owned by current thread", or a bad pointer).
 *
 * Build: sh semtest.sh syncstress.  Run in macOS:
 *	syncstress [SECONDS [WORKERS [QUEUES [HOW]]]]
 * HOW: 1 the queues are also suspended and resumed, 2 the workers come from
 * concurrent queues, 3 both.
 */
#include <dispatch/dispatch.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#define	MAXQ	16

struct q {
	dispatch_queue_t	dq, inner;	/* inner targets dq */
	atomic_int		in;		/* threads inside */
	unsigned long		n;		/* changed only inside */
	atomic_ulong		want;
};

static struct q qs[MAXQ];
static int nq = 4;
static int pauses;
static atomic_int stop, bad;
static atomic_ulong syncs, asyncs;

static void
inside(void *arg)
{
	struct q *q = arg;
	volatile int spin = (int)(q->n % 64) * 8;

	if (atomic_fetch_add(&q->in, 1) != 0)
		atomic_fetch_add(&bad, 1);
	q->n++;
	while (spin-- > 0)
		;
	if (q->n % 4096 == 0)
		usleep(200);
	atomic_fetch_sub(&q->in, 1);
}

static void
work(void *arg)
{
	unsigned r = (unsigned)(uintptr_t)arg * 2654435761u + 1;

	while (!atomic_load(&stop)) {
		struct q *q = &qs[(r >> 8) % nq];

		r = r * 1103515245u + 12345;
		atomic_fetch_add(&q->want, 1);
		if (pauses && (r >> 12) % 64 == 0) {
			dispatch_suspend(q->dq);
			if ((r >> 24) % 2)
				usleep(20);
			dispatch_resume(q->dq);
		}
		switch ((r >> 16) % 8) {
		case 0:
			dispatch_async_f(q->dq, q, inside);
			atomic_fetch_add(&asyncs, 1);
			break;
		case 1:
			dispatch_async_f(q->inner, q, inside);
			atomic_fetch_add(&asyncs, 1);
			break;
		case 2:
		case 3:
			dispatch_sync_f(q->inner, q, inside);
			atomic_fetch_add(&syncs, 1);
			break;
		default:
			dispatch_sync_f(q->dq, q, inside);
			atomic_fetch_add(&syncs, 1);
			break;
		}
		if ((r >> 20) % 256 == 0)
			usleep(100);		/* let the queues run empty */
	}
}

int
main(int argc, char **argv)
{
	static const long prio[] = { DISPATCH_QUEUE_PRIORITY_HIGH,
	    DISPATCH_QUEUE_PRIORITY_DEFAULT, DISPATCH_QUEUE_PRIORITY_LOW,
	    DISPATCH_QUEUE_PRIORITY_BACKGROUND };
	int secs = argc > 1 ? atoi(argv[1]) : 10;
	int workers = argc > 2 ? atoi(argv[2]) : 8;
	dispatch_group_t g = dispatch_group_create();
	int lost = 0;

	if (argc > 3)
		nq = atoi(argv[3]);
	if (nq < 1 || nq > MAXQ)
		nq = 4;
	for (int i = 0; i < nq; i++) {
		qs[i].dq = dispatch_queue_create("syncstress", NULL);
		qs[i].inner = dispatch_queue_create("syncstress.inner", NULL);
		dispatch_set_target_queue(qs[i].inner, qs[i].dq);
	}
	pauses = argc > 4 && atoi(argv[4]) & 1;
	for (int i = 0; i < workers; i++) {
		dispatch_queue_t from = dispatch_get_global_queue(prio[i % 4], 0);

		if (argc > 4 && atoi(argv[4]) & 2) {
			/* through a concurrent queue, as SpotlightIndex's */
			dispatch_queue_t c = dispatch_queue_create("syncstress.c",
			    DISPATCH_QUEUE_CONCURRENT);

			dispatch_set_target_queue(c, from);
			from = c;
		}
		dispatch_group_async_f(g, from, (void *)(uintptr_t)(i + 1), work);
	}
	for (int s = 0; s < secs; s++) {
		sleep(1);
		if (atomic_load(&bad) != 0)
			break;
	}
	atomic_store(&stop, 1);
	if (dispatch_group_wait(g, dispatch_time(DISPATCH_TIME_NOW,
	    10 * NSEC_PER_SEC)) != 0) {
		printf("FAIL: a worker hangs in dispatch_sync\n");
		return (1);
	}
	for (int i = 0; i < nq; i++) {
		dispatch_sync_f(qs[i].inner, &qs[i], inside);
		dispatch_sync_f(qs[i].dq, &qs[i], inside);
		if (qs[i].n != atomic_load(&qs[i].want) + 2)
			lost++;
	}
	printf("%s: %lu syncs, %lu asyncs, %d times two threads in a queue, "
	    "%d queues with a wrong count\n", atomic_load(&bad) == 0 &&
	    lost == 0 ? "PASS" : "FAIL", atomic_load(&syncs),
	    atomic_load(&asyncs), atomic_load(&bad), lost);
	return (atomic_load(&bad) != 0 || lost != 0);
}
