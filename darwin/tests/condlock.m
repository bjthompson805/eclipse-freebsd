/*
 * NSConditionLock's lockWhenCondition:, as AOSKit waits for a request
 * (AOSTransactionWaitUntilFinished): one thread waits for condition 1,
 * another sets it after a delay. The wait must not return before that.
 * Nothing leaves the Mac.
 *
 * Build: sh darwin/tests/foundtest.sh condlock
 * Run: condlock [rounds] [delay in ms]; prints each early return.
 */
#import <Foundation/Foundation.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>

@interface Round : NSObject {
@public
	NSConditionLock *lock;
	atomic_int done;
	useconds_t delay;
}
- (void)finish:(id)arg;
@end

@implementation Round
- (void)finish:(id)arg
{
	usleep(delay);
	[lock lock];
	atomic_store(&done, 1);
	[lock unlockWithCondition:1];
}
@end

/* how: 0 a new NSThread finishes, 1 a dispatch worker waits for one */
static int
wait_once(useconds_t delay, int how, int round)
{
	Round *r = [[Round alloc] init];
	__block int early = 0;
	__block double ms = 0;
	void (^body)(void) = ^{
		NSDate *t = [NSDate date];

		[NSThread detachNewThreadSelector:@selector(finish:)
		    toTarget:r withObject:nil];
		[r->lock lockWhenCondition:1];
		early = !atomic_load(&r->done) || [r->lock condition] != 1;
		ms = -[t timeIntervalSinceNow] * 1000;
		[r->lock unlock];
	};

	r->lock = [[NSConditionLock alloc] initWithCondition:0];
	r->delay = delay;
	if (how == 0)
		body();
	else
		dispatch_sync(dispatch_queue_create("condlock", NULL), ^{
			dispatch_semaphore_t s = dispatch_semaphore_create(0);

			dispatch_async(dispatch_get_global_queue(0, 0), ^{
				body();
				dispatch_semaphore_signal(s);
			});
			dispatch_semaphore_wait(s, DISPATCH_TIME_FOREVER);
		});
	if (early)
		printf("FAIL: round %d, how %d: returned after %.2f ms, "
		    "%u ms expected\n", round, how, ms, delay / 1000);
	return (early);
}

int
main(int argc, char **argv)
{
	int rounds = argc > 1 ? atoi(argv[1]) : 100;
	useconds_t delay = (argc > 2 ? atoi(argv[2]) : 20) * 1000;
	int bad = 0;

	for (int i = 0; i < rounds; i++) {
		@autoreleasepool {
			bad += wait_once(delay, 0, i);
			bad += wait_once(delay, 1, i);
		}
	}
	printf("%s: %d of %d waits returned early\n", bad ? "FAIL" : "PASS",
	    bad, rounds * 2);
	return (bad != 0);
}
