/*
 * seventtest: IOSurfaceSharedEvent through Apple's IOSurface.framework, in
 * the Apple jail (darwin_iosevent.c): create, set and read the value, wait
 * (reached, timing out, woken by another thread), import by Mach port
 * (both see one value), and listeners (notified when the value is reached,
 * at once when it already is).  CAMetalDisplayLink paces itself by these.
 * Build: sh seventtest.sh; run: copy to the Apple root, then
 * jexec apple /private/var/tmp/seventtest
 */
#import <Foundation/Foundation.h>
#include <dispatch/dispatch.h>
#include <objc/message.h>
#include <time.h>

static int passed, failed;

static void
expect(int ok, NSString *what)
{
	printf("%s: %s\n", ok ? "ok" : "FAIL", what.UTF8String);
	if (ok)
		passed++;
	else
		failed++;
}

static double
now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (ts.tv_sec + ts.tv_nsec / 1e9);
}

#define	MSG(r, o, s, ...) ((r (*)(id, SEL, ...))objc_msgSend)(o, \
	NSSelectorFromString(s), ##__VA_ARGS__)

static uint64_t
value(id ev)
{
	return (((uint64_t (*)(id, SEL))objc_msgSend)(ev,
	    NSSelectorFromString(@"signaledValue")));
}

static void
set(id ev, uint64_t v)
{
	((void (*)(id, SEL, uint64_t))objc_msgSend)(ev,
	    NSSelectorFromString(@"setSignaledValue:"), v);
}

static BOOL
waitfor(id ev, uint64_t v, uint64_t ms)
{
	return (((BOOL (*)(id, SEL, uint64_t, uint64_t))objc_msgSend)(ev,
	    NSSelectorFromString(@"waitUntilSignaledValue:timeoutMS:"), v, ms));
}

int
main(void)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	@autoreleasepool {
		Class E = NSClassFromString(@"IOSurfaceSharedEvent");
		Class L = NSClassFromString(@"IOSurfaceSharedEventListener");
		expect(E != nil && L != nil, @"IOSurfaceSharedEvent and its "
		    "listener class");
		if (E == nil || L == nil)
			return (1);

		id ev = ((id (*)(id, SEL, uint64_t))objc_msgSend)([E alloc],
		    NSSelectorFromString(@"initWithOptions:"), 0);
		expect(ev != nil && value(ev) == 0,
		    @"initWithOptions: an event at 0");
		if (ev == nil)
			return (1);
		set(ev, 5);
		expect(value(ev) == 5, @"setSignaledValue: 5 reads back 5");

		double t = now();
		expect(waitfor(ev, 5, 10) && now() - t < 0.05,
		    @"waitUntilSignaledValue: 5: reached at once");
		t = now();
		BOOL got = waitfor(ev, 6, 100);
		double took = now() - t;
		expect(!got && took >= 0.09 && took < 1.0, [NSString
		    stringWithFormat:@"waitUntilSignaledValue: 6, 100 ms: times "
		    "out (%.3f s)", took]);

		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC),
		    dispatch_get_global_queue(0, 0), ^{ set(ev, 6); });
		t = now();
		got = waitfor(ev, 6, 5000);
		took = now() - t;
		expect(got && took < 1.0, [NSString stringWithFormat:
		    @"waitUntilSignaledValue: 6, woken by another thread's set "
		    "(%.3f s)", took]);

		/* the same event through its Mach port */
		uint32_t port = ((uint32_t (*)(id, SEL))objc_msgSend)(ev,
		    NSSelectorFromString(@"eventPort"));
		id ev2 = ((id (*)(id, SEL, uint32_t))objc_msgSend)([E alloc],
		    NSSelectorFromString(@"initWithMachPort:"), port);
		expect(ev2 != nil && value(ev2) == 6, [NSString stringWithFormat:
		    @"initWithMachPort: the same event (value %llu)",
		    ev2 ? (unsigned long long)value(ev2) : 0ULL]);
		if (ev2 != nil) {
			set(ev2, 8);
			expect(value(ev) == 8, @"set through the import: the "
			    "first sees 8");
		}

		/* listeners */
		dispatch_queue_t q = dispatch_queue_create("seventtest", NULL);
		id l = ((id (*)(id, SEL, id))objc_msgSend)([L alloc],
		    NSSelectorFromString(@"initWithDispatchQueue:"), q);
		expect(l != nil, @"initWithDispatchQueue: a listener");
		__block uint64_t seen = 0, seen2 = 0;
		dispatch_semaphore_t s = dispatch_semaphore_create(0);
		void (^b)(id, uint64_t) = ^(id e, uint64_t v) {
			(void)e;
			seen = v;
			dispatch_semaphore_signal(s);
		};
		((void (*)(id, SEL, id, uint64_t, id))objc_msgSend)(ev,
		    NSSelectorFromString(@"notifyListener:atValue:block:"), l, 10,
		    b);
		expect(dispatch_semaphore_wait(s, dispatch_time(DISPATCH_TIME_NOW,
		    200 * NSEC_PER_MSEC)) != 0, @"notifyListener: at 10, value "
		    "8: not yet");
		set(ev, 10);
		expect(dispatch_semaphore_wait(s, dispatch_time(DISPATCH_TIME_NOW,
		    NSEC_PER_SEC)) == 0 && seen == 10, [NSString stringWithFormat:
		    @"set 10: the block runs with 10 (%llu)",
		    (unsigned long long)seen]);
		((void (*)(id, SEL, id, uint64_t, id))objc_msgSend)(ev,
		    NSSelectorFromString(@"notifyListener:atValue:block:"), l, 4,
		    ^(id e, uint64_t v) {
			(void)e;
			seen2 = v;
			dispatch_semaphore_signal(s);
		});
		expect(dispatch_semaphore_wait(s, dispatch_time(DISPATCH_TIME_NOW,
		    NSEC_PER_SEC)) == 0 && seen2 == 10, @"notifyListener: at 4, "
		    "already 10: at once");

		printf("seventtest: %d/%d passed\n", passed, passed + failed);
		return (failed != 0);
	}
}
