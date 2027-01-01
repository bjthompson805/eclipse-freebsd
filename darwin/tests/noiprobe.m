/*
 * noiprobe [SECONDS]: the networks macOS's network monitor (symptomsd) tells
 * its clients of, and their link quality, as dasd asks for them: it holds
 * background transfers back where the quality is too low.
 * Build: sh foundtest.sh noiprobe; run in the Apple jail.
 */
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <stdlib.h>

@interface Delegate : NSObject
@end
@implementation Delegate
- (void)show:(id)noi as:(const char *)what
{
	printf("%s: %s\n", what, [[noi description] UTF8String]);
	for (NSString *k in @[ @"interface", @"interfaceSubtype", @"linkQuality",
	    @"interfaceName", @"predictions" ]) {
		@try {
			printf("  %s: %s\n", [k UTF8String],
			    [[[noi valueForKey:k] description] UTF8String]);
		} @catch (NSException *e) {
			printf("  %s: no such key\n", [k UTF8String]);
		}
	}
	fflush(stdout);
}
- (void)didStartTrackingNOI:(id)noi { [self show:noi as:"started"]; }
- (void)didStopTrackingNOI:(id)noi { [self show:noi as:"stopped"]; }
- (void)didStopTrackingAllNOIs:(id)x { printf("stopped all\n"); }
@end

int
main(int argc, char **argv)
{
	int secs = argc > 1 ? atoi(argv[1]) : 5;

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (dlopen("/System/Library/PrivateFrameworks/Symptoms.framework/"
	    "Frameworks/SymptomPresentationFeed.framework/"
	    "SymptomPresentationFeed", RTLD_NOW) == NULL) {
		fprintf(stderr, "%s\n", dlerror());
		return (1);
	}
	id m = [[NSClassFromString(@"NWNetworkOfInterestManager") alloc] init];
	Delegate *d = [[Delegate alloc] init];
	if (m == nil)
		return (1);
	[m setValue:d forKey:@"delegate"];
	/* 1 Wi-Fi, 2 cellular, 3 wired: 4 and 5 to see what there is */
	for (long t = 1; t <= 5; t++)
		((void (*)(id, SEL, long, id))objc_msgSend)(m,
		    sel_registerName("trackNOIAnyForInterfaceType:options:"),
		    t, nil);
	[[NSRunLoop currentRunLoop] runUntilDate:
	    [NSDate dateWithTimeIntervalSinceNow:secs]];
	printf("done\n");
	return (0);
}
