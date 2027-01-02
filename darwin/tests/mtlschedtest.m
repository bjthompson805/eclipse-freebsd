/*
 * mtlschedtest: how long waitUntilScheduled and waitUntilCompleted take, with
 * several threads that each have a queue and submit small work, as WebKit's
 * GPU process does (CoreAnimation waits until each piece is scheduled).
 * Work is scheduled once the kernel has it, so that wait must be short, and
 * no wait may last longer than what the GPU does: FAIL if the median of the
 * scheduled ones is over 0.3 ms or any wait is over 100 ms.
 *
 * Build: sh foundtest.sh mtlschedtest Metal; run in the Apple jail.
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#define	THREADS	4
#define	N	400

static double sched[THREADS * N], done[THREADS * N];
static id<MTLDevice> dev;

static double
ms(void)
{

	return (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6);
}

static int
cmp(const void *a, const void *b)
{
	double x = *(const double *)a, y = *(const double *)b;

	return (x < y ? -1 : x > y);
}

/*
 * As CoreAnimation under WebKit: the work is submitted and waited for on a
 * dispatch queue, while the thread that wants it waits for the queue.
 */
static void *
submit_on_queue(void *arg)
{
	const long k = (long)arg;
	id<MTLCommandQueue> q = [dev newCommandQueue];
	id<MTLBuffer> b = [dev newBufferWithLength:65536
	    options:MTLResourceStorageModeShared];
	dispatch_queue_t dq = dispatch_queue_create("draw",
	    dispatch_queue_attr_make_with_qos_class(NULL,
	    k & 1 ? QOS_CLASS_USER_INTERACTIVE : QOS_CLASS_UTILITY, 0));

	pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
	for (int i = 0; i < N; i++) {
		double t0 = ms();
		double *s = &sched[k * N + i];

		dispatch_async(dq, ^{
			@autoreleasepool {
				id<MTLCommandBuffer> cb = [q commandBuffer];
				id<MTLBlitCommandEncoder> e =
				    [cb blitCommandEncoder];
				double t1;

				[e fillBuffer:b range:NSMakeRange(0, 65536)
				    value:(uint8_t)i];
				[e endEncoding];
				[cb addCompletedHandler:^(id<MTLCommandBuffer> c) {
				}];
				t1 = ms();
				[cb commit];
				[cb waitUntilScheduled];
				*s = ms() - t1;
			}
		});
		if (i % 3 != 0)
			usleep((useconds_t)(random() % 300));
		dispatch_sync(dq, ^{
		});
		done[k * N + i] = ms() - t0;
		usleep((useconds_t)(random() % 2000));
	}
	return (NULL);
}

static void *
submit(void *arg)
{
	const long k = (long)arg;
	id<MTLCommandQueue> q = [dev newCommandQueue];
	id<MTLBuffer> b = [dev newBufferWithLength:65536
	    options:MTLResourceStorageModeShared];

	for (int i = 0; i < N; i++) {
		@autoreleasepool {
			id<MTLCommandBuffer> cb = [q commandBuffer];
			id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
			double t0, t1, t2;

			[e fillBuffer:b range:NSMakeRange(0, 65536) value:(uint8_t)i];
			[e endEncoding];
			/* some have a handler, as WebKit's do */
			if (i % 3 == 0)
				[cb addCompletedHandler:^(id<MTLCommandBuffer> c) {
					usleep(200);
				}];
			t0 = ms();
			[cb commit];
			[cb waitUntilScheduled];
			t1 = ms();
			if (i % 2 == 0)
				[cb waitUntilCompleted];
			t2 = ms();
			sched[k * N + i] = t1 - t0;
			done[k * N + i] = t2 - t0;
			usleep((useconds_t)(random() % 2000));
		}
	}
	return (NULL);
}

static bool
say(const char *name, double *t, double median)
{
	const int n = THREADS * N;

	qsort(t, n, sizeof(t[0]), cmp);
	printf("%s: median %.3f ms, 99%% %.3f, longest %.1f, %s\n", name,
	    t[n / 2], t[n * 99 / 100], t[n - 1],
	    t[n / 2] <= median && t[n - 1] <= 100 ? "ok" : "FAIL");
	return (t[n / 2] <= median && t[n - 1] <= 100);
}

int
main(void)
{
	@autoreleasepool {
		pthread_t th[THREADS];
		bool ok;

		dev = MTLCreateSystemDefaultDevice();
		for (long i = 0; i < THREADS; i++)
			pthread_create(&th[i], NULL, i < THREADS / 2 ?
			    submit : submit_on_queue, (void *)i);
		for (int i = 0; i < THREADS; i++)
			pthread_join(th[i], NULL);
		ok = say("scheduled", sched, 0.3);
		ok &= say("completed", done, 100);
		printf("%s\n", ok ? "PASS" : "FAIL");
		return (ok ? 0 : 1);
	}
}
