/*
 * Darling's Foundation and FSEvents under darwin.ko: strings, collections,
 * NSFileManager, NSProcessInfo, a property list round trip, and an
 * FSEventStream (native_inotify.c's kqueue layer) seeing a file created and
 * written in a watched directory.
 * Build: foundtest.sh.  Run: foundtest <scratch dir>
 */
#import <Foundation/Foundation.h>
#include <CoreServices/CoreServices.h>
#include <stdio.h>
#include <unistd.h>

static int fails, checks;

#define CHECK(cond, ...) do {						\
	checks++;							\
	printf((cond) ? "ok   " : "FAIL ");				\
	if (!(cond))							\
		fails++;						\
	printf(__VA_ARGS__);						\
	printf("\n");							\
	fflush(stdout);							\
} while (0)

static NSMutableArray *seen;

static void
fsevents_cb(ConstFSEventStreamRef s, void *info, size_t n, void *paths,
    const FSEventStreamEventFlags flags[], const FSEventStreamEventId ids[])
{
	char **p = paths;
	size_t i;

	(void)s; (void)info; (void)ids;
	@synchronized (seen) {
		for (i = 0; i < n; i++)
			[seen addObject: [NSString stringWithFormat: @"%s %#x",
			    p[i], (unsigned)flags[i]]];
	}
}

int
main(int argc, char **argv)
{
	@autoreleasepool {
		NSString *dir = [NSString stringWithUTF8String:
		    argc > 1 ? argv[1] : "/tmp"];
		NSString *s = [NSString stringWithFormat: @"%@-%d", @"hello", 42];
		CHECK([s isEqualToString: @"hello-42"] && [s length] == 8,
		    "NSString format: %s", [s UTF8String]);
		NSArray *a = [@"b,a,c" componentsSeparatedByString: @","];
		a = [a sortedArrayUsingSelector: @selector(compare:)];
		CHECK([[a componentsJoinedByString: @""] isEqualToString: @"abc"],
		    "NSArray sort/join");
		NSDictionary *d = @{ @"k": @[ @1, @2 ], @"s": @"v" };
		NSData *pl = [NSPropertyListSerialization dataWithPropertyList: d
		    format: NSPropertyListBinaryFormat_v1_0 options: 0 error: NULL];
		NSDictionary *d2 = [NSPropertyListSerialization
		    propertyListWithData: pl options: 0 format: NULL error: NULL];
		CHECK([d isEqual: d2], "binary plist round trip (%lu bytes)",
		    (unsigned long)[pl length]);
		NSProcessInfo *pi = [NSProcessInfo processInfo];
		CHECK([pi processIdentifier] == getpid() &&
		    [[pi operatingSystemVersionString] length] > 0,
		    "NSProcessInfo: %s", [[pi operatingSystemVersionString]
		    UTF8String]);

		NSFileManager *fm = [NSFileManager defaultManager];
		NSString *w = [dir stringByAppendingPathComponent: @"foundtest.d"];
		[fm removeItemAtPath: w error: NULL];
		CHECK([fm createDirectoryAtPath: w withIntermediateDirectories: YES
		    attributes: nil error: NULL], "NSFileManager mkdir");

		/* FSEvents on the directory */
		seen = [[NSMutableArray alloc] init];
		FSEventStreamRef st = FSEventStreamCreate(NULL, fsevents_cb, NULL,
		    (__bridge CFArrayRef)@[ w ], kFSEventStreamEventIdSinceNow, 0.05,
		    kFSEventStreamCreateFlagFileEvents | kFSEventStreamCreateFlagNoDefer);
		dispatch_queue_t q = dispatch_queue_create("fse", NULL);
		FSEventStreamSetDispatchQueue(st, q);
		CHECK(FSEventStreamStart(st), "FSEventStreamStart");
		usleep(100000);

		NSString *f = [w stringByAppendingPathComponent: @"a.txt"];
		CHECK([@"data" writeToFile: f atomically: NO
		    encoding: NSUTF8StringEncoding error: NULL], "write a file");
		NSString *back = [NSString stringWithContentsOfFile: f
		    encoding: NSUTF8StringEncoding error: NULL];
		CHECK([back isEqualToString: @"data"], "read it back");
		NSArray *ls = [fm contentsOfDirectoryAtPath: w error: NULL];
		CHECK([ls isEqual: @[ @"a.txt" ]], "contentsOfDirectory");

		usleep(500000);
		FSEventStreamStop(st);
		FSEventStreamInvalidate(st);
		FSEventStreamRelease(st);
		BOOL created = NO;
		@synchronized (seen) {
			for (NSString *e in seen)
				if ([e hasPrefix: f] &&
				    ([e hasSuffix: @"0x100"] || [e rangeOfString:
				    @"0x1"].location != NSNotFound))
					created = YES;
			printf("     events: %s\n", [[seen description]
			    UTF8String]);
		}
		CHECK(created, "FSEvents reported %s", [f UTF8String]);
		[fm removeItemAtPath: w error: NULL];
	}
	printf("%d/%d checks passed\n", checks - fails, checks);
	return (fails != 0);
}
