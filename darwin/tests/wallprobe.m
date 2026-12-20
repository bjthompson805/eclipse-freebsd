/*
 * wallprobe [PICTURE]: sets the desktop picture of every screen, as an
 * application does (-[NSWorkspace setDesktopImageURL:forScreen:options:
 * error:], which goes to WallpaperAgent), and prints what each screen has
 * before and after.  AppKit is loaded at run time (Darling's isn't the
 * Apple root's).  Build: sh foundtest.sh wallprobe; run in the Apple jail
 * as the user, in the user's session (launchctl asuser).
 */
#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <stdio.h>

int
main(int argc, char **argv)
{
	@autoreleasepool {
		NSString *pic = argc > 1 ? @(argv[1]) :
		    @"/System/Library/Desktop Pictures/Sonoma.heic";
		NSURL *url = [NSURL fileURLWithPath:pic];
		id ws, screens;

		setvbuf(stdout, NULL, _IONBF, 0);
		if (dlopen("/System/Library/Frameworks/AppKit.framework/AppKit",
		    RTLD_NOW) == NULL) {
			printf("dlopen AppKit: %s\n", dlerror());
			return (1);
		}
		ws = [objc_getClass("NSWorkspace")
		    performSelector:@selector(sharedWorkspace)];
		screens = [objc_getClass("NSScreen")
		    performSelector:@selector(screens)];
		printf("%lu screens\n", (unsigned long)[screens count]);
		for (id s in screens) {
			NSError * __autoreleasing err = nil;
			id before = ((id (*)(id, SEL, id))objc_msgSend)(ws,
			    @selector(desktopImageURLForScreen:), s);
			BOOL ok = ((BOOL (*)(id, SEL, id, id, id,
			    NSError * __autoreleasing *))objc_msgSend)(ws,
			    @selector(setDesktopImageURL:forScreen:options:error:),
			    url, s, @{}, &err);
			id after = ((id (*)(id, SEL, id))objc_msgSend)(ws,
			    @selector(desktopImageURLForScreen:), s);
			printf("%s: %s -> %s (%s%s)\n",
			    [[s description] UTF8String],
			    [[before path] UTF8String] ?: "none",
			    [[after path] UTF8String] ?: "none", ok ? "ok" :
			    "failed: ", ok ? "" : err.description.UTF8String);
		}
	}
	return (0);
}
