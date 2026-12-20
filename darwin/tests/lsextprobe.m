/*
 * lsextprobe [PATH]: LaunchServices' application extension record for an
 * extension bundle, found by its URL and by its bundle identifier, the
 * lookups runningboardd makes to launch an ExtensionKit extension (it
 * failed with -10814, kLSApplicationNotFoundErr, for every one).  Also the
 * record's own URL, to compare with PATH.  The classes are looked up at
 * run time (Darling's CoreServices, linked against, has none of them).
 * Build: sh foundtest.sh lsextprobe; run in the Apple jail, as root and as
 * the user.
 */
#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <stdio.h>
#include <unistd.h>

/* -init...: consumes its receiver, as ARC must know */
typedef id (*init_fn)(__attribute__((ns_consumed)) id, SEL, id,
    NSError * __autoreleasing *);

static void
show(const char *what, id rec, NSError *err)
{
	if (rec == nil) {
		printf("  %s: nil, %s\n", what,
		    err != nil ? err.description.UTF8String : "no error");
		return;
	}
	id bid = [rec respondsToSelector:@selector(bundleIdentifier)] ?
	    [rec performSelector:@selector(bundleIdentifier)] : nil;
	id url = [rec respondsToSelector:@selector(URL)] ?
	    [rec performSelector:@selector(URL)] : nil;
	printf("  %s: %s %s %s\n", what, class_getName([rec class]),
	    [[bid description] UTF8String], [[url path] UTF8String]);
}

int
main(int argc, char **argv)
{
	@autoreleasepool {
		NSString *path = argc > 1 ? @(argv[1]) :
		    @"/System/Library/ExtensionKit/Extensions/WallpaperAerialsExtension.appex";
		NSString *bid = argc > 2 ? @(argv[2]) :
		    @"com.apple.wallpaper.extension.aerials";
		NSURL *url = [NSURL fileURLWithPath:path];
		Class ext = objc_getClass("LSApplicationExtensionRecord");
		Class bundle = objc_getClass("LSBundleRecord");
		NSError * __autoreleasing err;
		id rec;

		setvbuf(stdout, NULL, _IONBF, 0);
		printf("uid %d, %s\n", getuid(), path.UTF8String);
		if (ext == Nil) {
			printf("  no LSApplicationExtensionRecord\n");
			return (1);
		}
		if ([ext instancesRespondToSelector:@selector(initWithURL:error:)]) {
			err = nil;
			rec = ((init_fn)objc_msgSend)(
			    [ext alloc], @selector(initWithURL:error:), url, &err);
			show("extension record by URL", rec, err);
		} else
			printf("  no -[LSApplicationExtensionRecord initWithURL:error:]\n");
		if ([ext instancesRespondToSelector:
		    @selector(initWithBundleIdentifier:error:)]) {
			err = nil;
			rec = ((init_fn)objc_msgSend)(
			    [ext alloc], @selector(initWithBundleIdentifier:error:),
			    bid, &err);
			show("extension record by identifier", rec, err);
		}
		Class app = objc_getClass("LSApplicationRecord");
		NSURL *appurl = [NSURL fileURLWithPath:
		    @"/System/Applications/Calculator.app"];
		if (app != Nil && [app instancesRespondToSelector:
		    @selector(initWithURL:error:)]) {
			err = nil;
			rec = ((init_fn)objc_msgSend)([app alloc],
			    @selector(initWithURL:error:), appurl, &err);
			show("application record by URL (Calculator)", rec, err);
		}
		if (bundle != Nil && [bundle respondsToSelector:
		    @selector(bundleRecordForURL:error:)]) {
			err = nil;
			rec = ((id (*)(id, SEL, id, NSError **))objc_msgSend)(
			    bundle, @selector(bundleRecordForURL:error:), url, &err);
			show("bundle record for URL", rec, err);
		}
	}
	return (0);
}
