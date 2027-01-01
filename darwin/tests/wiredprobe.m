/*
 * wiredprobe [SECONDS]: NWPathEvaluator for each interface type, observed as
 * symptomsd observes it: the path at once, then each change.
 * Build: sh foundtest.sh wiredprobe; run in the Apple jail.
 */
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <stdio.h>
#include <stdlib.h>

@interface Watcher : NSObject
@end
@implementation Watcher
- (void)observeValueForKeyPath:(NSString *)k ofObject:(id)o
    change:(NSDictionary *)c context:(void *)x
{
	printf("type %ld %s: %s\n", (long)x, [k UTF8String],
	    [[c[NSKeyValueChangeNewKey] description] UTF8String]);
	fflush(stdout);
}
@end

int
main(int argc, char **argv)
{
	NSMutableArray *keep = [NSMutableArray array];
	Watcher *w = [[Watcher alloc] init];

	dlopen("/System/Library/Frameworks/Network.framework/Network",
	    RTLD_NOW);
	for (long t = 1; t <= 4; t++) {
		id p = [[NSClassFromString(@"NWParameters") alloc] init];
		[p setValue:@(t) forKey:@"requiredInterfaceType"];
		id e = ((id (*)(id, SEL, id, id))objc_msgSend)(
		    [NSClassFromString(@"NWPathEvaluator") alloc],
		    sel_registerName("initWithEndpoint:parameters:"), nil, p);
		id path = [e valueForKey:@"path"];
		printf("type %ld: status %s, %s\n", t,
		    [[[path valueForKey:@"status"] description] UTF8String],
		    [[path description] UTF8String]);
		for (NSString *k in @[ @"interface", @"scopedInterface",
		    @"directInterface", @"delegateInterface", @"isDirect",
		    @"isViable", @"supportsIPv4", @"supportsIPv6",
		    @"hasIPv4", @"gateways" ]) {
			@try {
				printf("  %s: %s\n", [k UTF8String],
				    [[[path valueForKey:k] description]
				    UTF8String]);
			} @catch (NSException *x) {
				printf("  %s: no such key\n", [k UTF8String]);
			}
		}
		[e addObserver:w forKeyPath:@"path"
		    options:NSKeyValueObservingOptionNew |
		    NSKeyValueObservingOptionInitial context:(void *)t];
		[keep addObject:e];
	}
	[[NSRunLoop currentRunLoop] runUntilDate:
	    [NSDate dateWithTimeIntervalSinceNow:argc > 1 ? atoi(argv[1]) : 2]];
	return (0);
}
