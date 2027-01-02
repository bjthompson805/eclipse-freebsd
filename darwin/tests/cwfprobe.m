/*
 * cwfprobe [-s | -d] [TYPE...]: what a program without Wi-Fi entitlements
 * gets from airportd, which refuses its connection
 * (com.apple.private.corewifi-xpc).
 * First through NSXPCConnection itself, then through CoreWiFi's
 * CWFInterface, which Safari's password code asks for events of TYPE
 * (default 1): the handlers called in 3 seconds and the CPU time used.
 * A client that is told "interrupted" again and again reconnects for ever:
 * CoreWiFi keeps an event it was refused, and the next request starts it
 * ("cwfprobe 1 3").  A Mac's sandbox denies an app the lookup, and the
 * connection is invalid instead (darwin_sandbox_check() in darwin_cs.c).
 * -s: sandboxed as a daemon is, without the app sandbox's entitlement: not
 * denied, so this loops too.  -d: sandboxed, and another service, one
 * always denied, in the place of airportd's: what Safari must get.  For
 * Safari itself, open its password list from a sign-in page: its log must
 * say "CWFInterface XPC connection invalidated", once a connection.
 *
 * Build: sh foundtest.sh cwfprobe; run in the Apple jail.
 */
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

@protocol Nothing
- (void)nothing:(void (^)(void))reply;
@end

@interface NSObject (CWFInterface)
- (id)initWithServiceType:(long)type;
- (long)defaultServiceType;
- (void)activate;
- (void)invalidate;
- (void)setInterruptionHandler:(void (^)(void))h;
- (void)setInvalidationHandler:(void (^)(void))h;
- (BOOL)startMonitoringEventType:(long)type error:(NSError **)error;
@end

static volatile int interrupted, invalidated;

/* libsystem_sandbox: a named profile of Apple's (flags 1) */
int sandbox_init(const char *profile, uint64_t flags, char **errorbuf);

/* -d: every Mach service is one that launchd denies a sandboxed process */
static id (*init_service)(id, SEL, NSString *, NSUInteger);

static id
init_denied(id self, SEL sel, NSString *name __unused, NSUInteger options)
{

	return (init_service(self, sel, @"com.apple.OSIntelligence.charging",
	    options));
}

static void
report(const char *what, clock_t c0)
{

	printf("%s: interrupted %d, invalidated %d, %.0f ms of CPU\n", what,
	    interrupted, invalidated, (clock() - c0) * 1e3 / CLOCKS_PER_SEC);
	interrupted = invalidated = 0;
}

int
main(int argc, char **argv)
{
	@autoreleasepool {
	while (argc > 1 && argv[1][0] == '-') {
		char *why = NULL;

		/* (kSBXProfileNoWriteExceptTemporary: a Mac's own name) */
		if (sandbox_init("no-write-except-temporary", 1, &why) != 0) {
			printf("sandbox_init: %s\n", why);
			return (1);
		}
		if (argv[1][1] == 'd') {
			Method m = class_getInstanceMethod(
			    [NSXPCConnection class],
			    @selector(initWithMachServiceName:options:));

			init_service = (void *)method_getImplementation(m);
			method_setImplementation(m, (IMP)init_denied);
		}
		argc--;
		argv++;
	}
	const long type = argc > 1 ? atol(argv[1]) : 1;
	NSXPCConnection *c;
	NSError *err = nil;
	clock_t c0 = clock();
	id cw;
	BOOL ok;

	setvbuf(stdout, NULL, _IONBF, 0);
	c = [[NSXPCConnection alloc] initWithMachServiceName:
	    @"com.apple.private.corewifi-xpc" options:0];
	c.remoteObjectInterface = [NSXPCInterface
	    interfaceWithProtocol:@protocol(Nothing)];
	c.interruptionHandler = ^{
		__sync_fetch_and_add(&interrupted, 1);
	};
	c.invalidationHandler = ^{
		__sync_fetch_and_add(&invalidated, 1);
	};
	[c resume];
	for (int i = 0; i < 3; i++) {
		[[c synchronousRemoteObjectProxyWithErrorHandler:^(NSError *e) {
			printf("message %d: %s %ld\n", i, e.domain.UTF8String,
			    (long)e.code);
		}] nothing:^{
			printf("message %d: answered\n", i);
		}];
	}
	usleep(500000);
	report("NSXPCConnection", c0);

	if (dlopen("/System/Library/PrivateFrameworks/CoreWiFi.framework/"
	    "CoreWiFi", RTLD_NOW) == NULL) {
		printf("%s\n", dlerror());
		return (1);
	}
	c0 = clock();
	cw = [NSClassFromString(@"CWFInterface") alloc];
	cw = [cw init];
	[cw setInterruptionHandler:^{
		__sync_fetch_and_add(&interrupted, 1);
	}];
	[cw setInvalidationHandler:^{
		__sync_fetch_and_add(&invalidated, 1);
	}];
	[cw activate];
	ok = [cw startMonitoringEventType:type error:&err];
	printf("CWFInterface: events of type %ld: %s (%s %ld)\n", type,
	    ok ? "yes" : "no", err.domain.UTF8String, (long)err.code);
	usleep(1000000);
	report("CWFInterface", c0);
	for (int i = 2; i < argc; i++) {	/* more requests */
		c0 = clock();
		err = nil;
		ok = [cw startMonitoringEventType:atol(argv[i]) error:&err];
		printf("CWFInterface: events of type %s too: %s (%s %ld)\n",
		    argv[i], ok ? "yes" : "no", err.domain.UTF8String,
		    (long)err.code);
		usleep(2000000);
		report("CWFInterface", c0);
	}
	}
	return (0);
}
