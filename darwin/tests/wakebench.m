/*
 * wakebench: how long a wakeup takes, for each way macOS's programs are
 * woken: the median and the 90th percentile of 200, in microseconds, each
 * from a program that has slept for a moment.
 *
 *	condition	a thread signals another's pthread condition
 *	semaphore	the same with a dispatch semaphore
 *	queue		dispatch_async to an idle queue, its block signals back
 *	port		a message to a port with a dispatch source (the way a
 *			driver's notification arrives)
 *	handler		an empty Metal command buffer, to its completed handler
 *	wait		the same, to the return of waitUntilCompleted
 *
 * Build: sh foundtest.sh wakebench Metal; run in the Apple jail.
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#define	N	200

static double t[N];
static volatile uint64_t start, end;

static uint64_t
now(void)
{

	return (clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
}

static int
cmp(const void *a, const void *b)
{
	double x = *(const double *)a, y = *(const double *)b;

	return (x < y ? -1 : x > y);
}

static void
say(const char *name)
{

	qsort(t, N, sizeof(t[0]), cmp);
	printf("%-10s %7.0f us, 90%%: %7.0f us\n", name, t[N / 2], t[N * 9 / 10]);
}

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cond = PTHREAD_COND_INITIALIZER, back = PTHREAD_COND_INITIALIZER;
static int turn;

static void *
waiter(void *arg)
{

	pthread_mutex_lock(&lock);
	for (int i = 0; i < N; i++) {
		while (turn == 0)
			pthread_cond_wait(&cond, &lock);
		end = now();
		turn = 0;
		pthread_cond_signal(&back);
	}
	pthread_mutex_unlock(&lock);
	return (NULL);
}

int
main(void)
{
	@autoreleasepool {
		dispatch_semaphore_t s = dispatch_semaphore_create(0);
		dispatch_semaphore_t go = dispatch_semaphore_create(0);
		dispatch_queue_t q = dispatch_queue_create("wakebench", NULL);
		pthread_t th;
		mach_port_t port;

		pthread_create(&th, NULL, waiter, NULL);
		for (int i = 0; i < N; i++) {
			usleep(1300);
			pthread_mutex_lock(&lock);
			start = now();
			turn = 1;
			pthread_cond_signal(&cond);
			while (turn == 1)
				pthread_cond_wait(&back, &lock);
			pthread_mutex_unlock(&lock);
			t[i] = (end - start) / 1e3;
		}
		pthread_join(th, NULL);
		say("condition");

		[NSThread detachNewThreadWithBlock:^{
			for (int i = 0; i < N; i++) {
				dispatch_semaphore_wait(go, DISPATCH_TIME_FOREVER);
				end = now();
				dispatch_semaphore_signal(s);
			}
		}];
		for (int i = 0; i < N; i++) {
			usleep(1300);
			start = now();
			dispatch_semaphore_signal(go);
			dispatch_semaphore_wait(s, DISPATCH_TIME_FOREVER);
			t[i] = (end - start) / 1e3;
		}
		say("semaphore");

		for (int i = 0; i < N; i++) {
			usleep(1300);
			start = now();
			dispatch_async(q, ^{
				end = now();
				dispatch_semaphore_signal(s);
			});
			dispatch_semaphore_wait(s, DISPATCH_TIME_FOREVER);
			t[i] = (end - start) / 1e3;
		}
		say("queue");

		mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port);
		mach_port_insert_right(mach_task_self(), port, port,
		    MACH_MSG_TYPE_MAKE_SEND);
		dispatch_source_t src = dispatch_source_create(
		    DISPATCH_SOURCE_TYPE_MACH_RECV, port, 0, q);
		dispatch_source_set_event_handler(src, ^{
			struct {
				mach_msg_header_t h;
				mach_msg_trailer_t t;
			} m;

			end = now();
			(void)mach_msg(&m.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
			    sizeof(m), port, 0, MACH_PORT_NULL);
			dispatch_semaphore_signal(s);
		});
		dispatch_resume(src);
		for (int i = 0; i < N; i++) {
			mach_msg_header_t h = {
				.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0),
				.msgh_size = sizeof(h),
				.msgh_remote_port = port,
			};

			usleep(1300);
			start = now();
			(void)mach_msg(&h, MACH_SEND_MSG, sizeof(h), 0,
			    MACH_PORT_NULL, 0, MACH_PORT_NULL);
			dispatch_semaphore_wait(s, DISPATCH_TIME_FOREVER);
			t[i] = (end - start) / 1e3;
		}
		say("port");

		id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
		id<MTLCommandQueue> mq = [dev newCommandQueue];
		static double w[N];
		for (int i = 0; i < N; i++) {
			@autoreleasepool {
				id<MTLCommandBuffer> cb = [mq commandBuffer];

				[cb addCompletedHandler:^(id<MTLCommandBuffer> b) {
					end = now();
				}];
				usleep(1300);
				start = now();
				[cb commit];
				[cb waitUntilCompleted];
				w[i] = (now() - start) / 1e3;
				t[i] = (end - start) / 1e3;
			}
		}
		say("handler");
		memcpy(t, w, sizeof(t));
		say("wait");
	}
	return (0);
}
