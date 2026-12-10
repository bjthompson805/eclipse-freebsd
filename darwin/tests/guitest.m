/*
 * guitest: AppKit on the native Darwin layer. Opens an NSWindow through
 * Darling's Wayland backend (Mach-O wayland-client from src/native/macho)
 * on the host compositor, draws into it, runs the event loop for a moment
 * and quits.
 *
 *   ./guitest [seconds]      default 3
 */
#import <AppKit/AppKit.h>
#include <stdio.h>
#include <stdlib.h>

static int passed, failed;

static void
expect(BOOL ok, const char *what)
{
	printf("%s: %s\n", ok ? "ok" : "FAIL", what);
	fflush(stdout);
	if (ok)
		passed++;
	else
		failed++;
}

@interface ColorView : NSView
@property int draws;
@end

@implementation ColorView
- (void)drawRect:(NSRect)rect
{
	[[NSColor colorWithCalibratedRed:0.2 green:0.5 blue:0.8 alpha:1] setFill];
	NSRectFill([self bounds]);
	[[NSColor whiteColor] setFill];
	NSRectFill(NSMakeRect(20, 20, 80, 40));
	self.draws++;
}
@end

int
main(int argc, char **argv)
{
	double seconds = argc > 1 ? atof(argv[1]) : 3;

	@autoreleasepool {
		NSApplication *app = [NSApplication sharedApplication];
		expect(app != nil, "NSApplication sharedApplication");
		[app setActivationPolicy:NSApplicationActivationPolicyRegular];

		NSWindow *win = [[NSWindow alloc]
		    initWithContentRect:NSMakeRect(100, 100, 400, 260)
		    styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
		    backing:NSBackingStoreBuffered defer:NO];
		expect(win != nil, "NSWindow created");
		[win setTitle:@"guitest (native Darwin on FreeBSD)"];
		ColorView *view = [[ColorView alloc]
		    initWithFrame:NSMakeRect(0, 0, 400, 260)];
		[win setContentView:view];
		[win makeKeyAndOrderFront:nil];
		[app activateIgnoringOtherApps:YES];
		expect([win isVisible], "window visible");

		[NSTimer scheduledTimerWithTimeInterval:seconds repeats:NO
		    block:^(NSTimer *t) {
			[app stop:nil];
			/* -stop takes effect after the next event. */
			[app postEvent:[NSEvent otherEventWithType:
			    NSEventTypeApplicationDefined location:NSZeroPoint
			    modifierFlags:0 timestamp:0 windowNumber:0
			    context:nil subtype:0 data1:0 data2:0] atStart:NO];
		}];
		[app run];

		printf("  drawRect called %d times, frame %s\n", view.draws,
		    [NSStringFromRect([win frame]) UTF8String]);
		expect(view.draws > 0, "content view drawn");
		[win close];
	}
	printf("guitest: %d/%d passed\n", passed, passed + failed);
	return failed != 0;
}
