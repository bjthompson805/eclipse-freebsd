/*
 * iconwin [PATH [SECONDS]]: a window with PATH's icon in it, as the Dock
 * shows one: -[NSWorkspace iconForFile:] as a layer's contents, 128x128
 * points, trilinear minification (the Dock's icons reach WindowServer as
 * 256x256 RGBA16Float textures with 6 levels, all zero).  A second layer
 * shows the same icon drawn into a plain RGBA8 bitmap first, to compare.
 * AppKit is loaded at run time.  Build: sh foundtest.sh iconwin; run in the
 * Apple jail as the user, in the session (launchctl asuser).
 */
#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <CoreGraphics/CoreGraphics.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>

/* objc_msgSend cast per argument type (never variadic: arm64 passes those
 * on the stack, where the method doesn't look) */
#define	SEND0(o, s) \
	((id (*)(id, SEL))objc_msgSend)((o), sel_registerName(s))
#define	SENDO(o, s, a) \
	((id (*)(id, SEL, id))objc_msgSend)((o), sel_registerName(s), (a))
#define	SENDB(o, s, a) \
	((void (*)(id, SEL, BOOL))objc_msgSend)((o), sel_registerName(s), (a))
#define	SENDL(o, s, a) \
	((void (*)(id, SEL, long))objc_msgSend)((o), sel_registerName(s), (a))

static id
layer_at(double x, double y, double size, id contents)
{
	id l = SEND0((id)objc_getClass("CALayer"), "layer");

	((void (*)(id, SEL, CGRect))objc_msgSend)(l,
	    sel_registerName("setFrame:"), CGRectMake(x, y, size, size));
	SENDO(l, "setContents:", contents);
	SENDO(l, "setMinificationFilter:", @"trilinear");
	return (l);
}

int
main(int argc, char **argv)
{
	@autoreleasepool {
		NSString *path = argc > 1 ? @(argv[1]) :
		    @"/System/Applications/App Store.app";
		double secs = argc > 2 ? atof(argv[2]) : 20;
		id app, ws, image, win, view, root, cg, cg8;
		CGRect r = CGRectMake(0, 0, 256, 256);
		CGContextRef c;
		CGColorSpaceRef cs;

		setvbuf(stdout, NULL, _IONBF, 0);
		if (dlopen("/System/Library/Frameworks/AppKit.framework/AppKit",
		    RTLD_NOW) == NULL) {
			printf("dlopen AppKit: %s\n", dlerror());
			return (1);
		}
		app = SEND0((id)objc_getClass("NSApplication"),
		    "sharedApplication");
		SENDL(app, "setActivationPolicy:", 0L);
		ws = SEND0((id)objc_getClass("NSWorkspace"), "sharedWorkspace");
		image = SENDO(ws, "iconForFile:", path);
		/* the icon as a CGImage, as AppKit gives it to a layer */
		cg = (__bridge id)((CGImageRef (*)(id, SEL, CGRect *, id, id))
		    objc_msgSend)(image, sel_registerName(
		    "CGImageForProposedRect:context:hints:"), &r, nil, nil);
		printf("icon %s: CGImage %zux%zu, %zu bits per pixel, "
		    "%zu per component, alpha info %u, bitmap info %#x\n",
		    path.UTF8String, CGImageGetWidth((CGImageRef)cg),
		    CGImageGetHeight((CGImageRef)cg),
		    CGImageGetBitsPerPixel((CGImageRef)cg),
		    CGImageGetBitsPerComponent((CGImageRef)cg),
		    CGImageGetAlphaInfo((CGImageRef)cg),
		    CGImageGetBitmapInfo((CGImageRef)cg));
		/* the same drawn into RGBA8 by the CPU */
		cs = CGColorSpaceCreateDeviceRGB();
		c = CGBitmapContextCreate(NULL, 256, 256, 8, 1024, cs,
		    kCGImageAlphaPremultipliedLast);
		CGContextDrawImage(c, r, (CGImageRef)cg);
		cg8 = (__bridge_transfer id)CGBitmapContextCreateImage(c);
		win = ((id (*)(id, SEL, CGRect, unsigned long, unsigned long,
		    BOOL))objc_msgSend)(SEND0((id)objc_getClass("NSWindow"),
		    "alloc"), sel_registerName(
		    "initWithContentRect:styleMask:backing:defer:"),
		    CGRectMake(200, 200, 320, 180), 1 | 2, 2, NO);
		SENDO(win, "setTitle:", @"iconwin: left as is, right RGBA8");
		view = SEND0(win, "contentView");
		SENDB(view, "setWantsLayer:", YES);
		root = SEND0(view, "layer");
		SENDO(root, "addSublayer:", layer_at(20, 20, 128, cg));
		SENDO(root, "addSublayer:", layer_at(170, 20, 128, cg8));
		SENDO(win, "makeKeyAndOrderFront:", nil);
		SENDB(app, "activateIgnoringOtherApps:", YES);
		printf("window up for %g s\n", secs);
		[[NSRunLoop currentRunLoop] runUntilDate:
		    [NSDate dateWithTimeIntervalSinceNow:secs]];
		CGContextRelease(c);
		CGColorSpaceRelease(cs);
	}
	return (0);
}
