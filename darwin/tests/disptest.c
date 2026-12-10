/*
 * libdispatch under darwin.ko: global queues (worker threads), serial
 * queues, groups, dispatch_after, sources.  Build: semtest.sh disptest.
 */
#include <dispatch/dispatch.h>
#include <stdatomic.h>
#include <stdio.h>
#include <unistd.h>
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
	fflush(stdout);							\
} while (0)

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
	dispatch_queue_t gq = dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0);
	dispatch_queue_t sq = dispatch_queue_create("test.serial", NULL);
	dispatch_semaphore_t sem = dispatch_semaphore_create(0);
	dispatch_group_t g = dispatch_group_create();
	__block atomic_long sum = 0;
	__block long serial_sum = 0;
	__block int order_ok = 1, last = -1;
	uint64_t t0;
	long r;

	dispatch_async(gq, ^{ dispatch_semaphore_signal(sem); });
	r = dispatch_semaphore_wait(sem,
	    dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC));
	CHECK(r == 0, "dispatch_async to a global queue ran");

	for (int i = 1; i <= 1000; i++)
		dispatch_group_async(g, gq, ^{ atomic_fetch_add(&sum, i); });
	r = dispatch_group_wait(g, dispatch_time(DISPATCH_TIME_NOW,
	    10 * NSEC_PER_SEC));
	CHECK(r == 0 && sum == 500500, "1000 group blocks, sum %ld",
	    (long)sum);

	for (int i = 0; i < 1000; i++)
		dispatch_async(sq, ^{
			if (i != last + 1)
				order_ok = 0;
			last = i;
			serial_sum += i;
		});
	dispatch_sync(sq, ^{ });
	CHECK(order_ok && serial_sum == 499500, "serial queue kept order");

	__block long applied = 0;
	dispatch_apply(100, gq, ^(size_t i) {
		__atomic_add_fetch(&applied, (long)i, __ATOMIC_SEQ_CST);
	});
	CHECK(applied == 4950, "dispatch_apply 100");

	t0 = now_ns();
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC),
	    gq, ^{ dispatch_semaphore_signal(sem); });
	r = dispatch_semaphore_wait(sem,
	    dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC));
	t0 = now_ns() - t0;
	CHECK(r == 0 && t0 >= 90000000 && t0 < 1000000000,
	    "dispatch_after 100 ms fired after %llu ms",
	    (unsigned long long)t0 / 1000000);

	__block int ticks = 0;
	dispatch_source_t timer = dispatch_source_create(
	    DISPATCH_SOURCE_TYPE_TIMER, 0, 0, sq);
	dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, 0),
	    20 * NSEC_PER_MSEC, 0);
	dispatch_source_set_event_handler(timer, ^{
		if (++ticks == 5)
			dispatch_semaphore_signal(sem);
	});
	dispatch_resume(timer);
	r = dispatch_semaphore_wait(sem,
	    dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC));
	dispatch_source_cancel(timer);
	CHECK(r == 0, "timer source ticked 5 times");

	/*
	 * Two read sources on one fd: Darwin keeps one knote per source
	 * (EV_UDATA_SPECIFIC), so both see the data.
	 */
	int fds[2];
	__block int fired1 = 0, fired2 = 0;
	pipe(fds);
	dispatch_source_t rs1 = dispatch_source_create(
	    DISPATCH_SOURCE_TYPE_READ, fds[0], 0, gq);
	dispatch_source_t rs2 = dispatch_source_create(
	    DISPATCH_SOURCE_TYPE_READ, fds[0], 0, gq);
	dispatch_source_set_event_handler(rs1, ^{
		if (__atomic_fetch_add(&fired1, 1, __ATOMIC_SEQ_CST) == 0)
			dispatch_semaphore_signal(sem);
	});
	dispatch_source_set_event_handler(rs2, ^{
		if (__atomic_fetch_add(&fired2, 1, __ATOMIC_SEQ_CST) == 0)
			dispatch_semaphore_signal(sem);
	});
	dispatch_resume(rs1);
	dispatch_resume(rs2);
	usleep(50000);
	write(fds[1], "x", 1);
	dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW,
	    2 * NSEC_PER_SEC));
	dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW,
	    2 * NSEC_PER_SEC));
	CHECK(fired1 > 0 && fired2 > 0,
	    "two read sources on one pipe both fired (%d, %d)", fired1, fired2);
	dispatch_source_cancel(rs1);
	dispatch_source_cancel(rs2);

	printf("%d of %d checks passed\n", checks - fails, checks);
	return (fails != 0);
}
