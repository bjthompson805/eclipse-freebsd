/*
 * inputtest: keyboard and pointer events into an AppKit window, through
 * Darling's Wayland backend (wl_seat, xkbcommon). Opens a window, logs
 * the events its view gets for a while, then checks them. Input comes
 * from inputtest.sh (hyprctl sendshortcut / movecursor).
 *
 *   ./inputtest [seconds]      default 8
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

@interface InputView : NSView
@property (strong) NSMutableString *typed;
@property int keyDowns, keyUps, moves, flags, clicks;
@property BOOL sawA, sawShiftA, sawShiftFlag, sawReturn, sawInside;
@end

@implementation InputView
- (BOOL)acceptsFirstResponder { return YES; }

- (void)keyDown:(NSEvent *)e
{
	NSString *c = [e characters];
	printf("  keyDown keyCode %u chars '%s' mods 0x%lx\n",
	    [e keyCode], [c UTF8String], (unsigned long)[e modifierFlags]);
	fflush(stdout);
	self.keyDowns++;
	[self.typed appendString:c];
	/*
	 * Characters and flags only: wtype's virtual keyboard sends a keymap
	 * of its own with arbitrary keycodes, so the macOS key codes
	 * (kVK_ANSI_A 0, kVK_Return 36) can't be checked with it.
	 */
	if ([c isEqualToString:@"a"])
		self.sawA = YES;
	/*
	 * wtype's keymap gives each key one level, so shift+a stays 'a'
	 * (with the shift flag); 'A' comes as its own key.
	 */
	if ([c isEqualToString:@"a"] &&
	    ([e modifierFlags] & NSEventModifierFlagShift))
		self.sawShiftFlag = YES;
	if ([c isEqualToString:@"A"])
		self.sawShiftA = YES;
	if ([c isEqualToString:@"\r"])
		self.sawReturn = YES;
}

- (void)mouseDown:(NSEvent *)e
{
	NSPoint p = [self convertPoint:[e locationInWindow] fromView:nil];

	printf("  mouseDown at (%.0f, %.0f) clickCount %ld\n", p.x, p.y,
	    (long)[e clickCount]);
	fflush(stdout);
	self.clicks++;
}

- (void)keyUp:(NSEvent *)e
{
	self.keyUps++;
}

- (void)flagsChanged:(NSEvent *)e
{
	self.flags++;
}

- (void)mouseMoved:(NSEvent *)e
{
	NSPoint p = [self convertPoint:[e locationInWindow] fromView:nil];

	if (self.moves++ < 3) {
		printf("  mouseMoved at (%.0f, %.0f)\n", p.x, p.y);
		fflush(stdout);
	}
	if (NSPointInRect(p, [self bounds]))
		self.sawInside = YES;
}

- (void)drawRect:(NSRect)r
{
	[[NSColor colorWithCalibratedRed:0.2 green:0.6 blue:0.3 alpha:1] setFill];
	NSRectFill([self bounds]);
}
@end

int
main(int argc, char **argv)
{
	double seconds = argc > 1 ? atof(argv[1]) : 8;

	@autoreleasepool {
		NSApplication *app = [NSApplication sharedApplication];
		[app setActivationPolicy:NSApplicationActivationPolicyRegular];
		NSWindow *win = [[NSWindow alloc]
		    initWithContentRect:NSMakeRect(100, 100, 400, 260)
		    styleMask:NSWindowStyleMaskTitled
		    backing:NSBackingStoreBuffered defer:NO];
		[win setTitle:@"inputtest"];
		InputView *v = [[InputView alloc]
		    initWithFrame:NSMakeRect(0, 0, 400, 260)];
		v.typed = [NSMutableString string];
		[win setContentView:v];
		[win setAcceptsMouseMovedEvents:YES];
		[win makeKeyAndOrderFront:nil];
		[win makeFirstResponder:v];
		[app activateIgnoringOtherApps:YES];
		printf("ready\n");
		fflush(stdout);

		[NSTimer scheduledTimerWithTimeInterval:seconds repeats:NO
		    block:^(NSTimer *t) {
			[app stop:nil];
			[app postEvent:[NSEvent otherEventWithType:
			    NSEventTypeApplicationDefined location:NSZeroPoint
			    modifierFlags:0 timestamp:0 windowNumber:0
			    context:nil subtype:0 data1:0 data2:0] atStart:NO];
		}];
		[app run];

		printf("  typed '%s', %d keyDown, %d keyUp, %d flagsChanged, "
		    "%d mouseMoved, %d mouseDown\n", [v.typed UTF8String],
		    v.keyDowns, v.keyUps, v.flags, v.moves, v.clicks);
		expect(v.sawA, "key a: keyDown 'a'");
		expect(v.sawShiftFlag, "shift held: the shift flag on keyDown");
		expect(v.sawShiftA, "key A: keyDown 'A'");
		expect(v.sawReturn, "Return: keyDown '\\r'");
		expect(v.keyUps > 0, "keyUp events");
		expect(v.sawInside, "mouseMoved inside the view");
		expect(v.clicks > 0, "mouseDown (left click)");
	}
	printf("inputtest: %d/%d passed\n", passed, passed + failed);
	return failed != 0;
}
