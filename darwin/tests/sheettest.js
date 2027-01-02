/*
 * sheettest: a window of its own that a sheet dims, to look at the windows'
 * corners (research/probes/corners.py). It asks macOS for no permission, as
 * controlling another application would. What was wrong showed only the first
 * time after macOS's start, for a few seconds: thin slanted lines beside the
 * corners, while CoreAnimation drew with its catch-all shader.
 *
 * Run in macOS as the logged-in user (osascript can't open script files there
 * yet, so as text):
 *	osascript -l JavaScript -e "$(cat sheettest.js)" [SECONDS]
 */
ObjC.import('Cocoa');

function spin(seconds)
{
	$.NSRunLoop.currentRunLoop.runUntilDate(
	    $.NSDate.dateWithTimeIntervalSinceNow(seconds));
}

function run(argv)
{
	const seconds = argv.length > 0 ? Number(argv[0]) : 6;
	const style = $.NSWindowStyleMaskTitled | $.NSWindowStyleMaskClosable |
	    $.NSWindowStyleMaskResizable;
	const app = $.NSApplication.sharedApplication;

	app.setActivationPolicy($.NSApplicationActivationPolicyRegular);
	app.finishLaunching;
	const w = $.NSWindow.alloc.initWithContentRectStyleMaskBackingDefer(
	    $.NSMakeRect(300, 250, 700, 420), style, $.NSBackingStoreBuffered,
	    false);
	w.title = 'sheettest';
	w.makeKeyAndOrderFront(null);
	app.activateIgnoringOtherApps(true);
	spin(1);

	const a = $.NSAlert.alloc.init;
	a.messageText = 'Sheet';
	a.informativeText = 'It closes by itself.';
	a.beginSheetModalForWindowCompletionHandler(w, null);
	spin(seconds);
	return 'done';	/* both windows go with the process */
}
