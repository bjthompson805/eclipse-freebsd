/*
 * iconprobe [PATH [OUT.png]]: PATH's icon as an application gets it
 * (-[NSWorkspace iconForFile:], which IconServices renders), drawn at
 * 128x128 points into a bitmap and written as a PNG, with how many of its
 * pixels aren't transparent (the Dock's icons came out fully transparent:
 * "Flattened representation is seemingly a fully transparent image").
 * AppKit is loaded at run time.  Build: sh foundtest.sh iconprobe; run in
 * the Apple jail as the user, in the session (launchctl asuser).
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
		NSString *path = argc > 1 ? @(argv[1]) :
		    @"/System/Applications/Calendar.app";
		NSString *out = argc > 2 ? @(argv[2]) : @"/private/tmp/icon.png";
		id ws, image, rep, png;
		long w = 256, h = 256, x, y, opaque = 0;
		unsigned char *px;

		setvbuf(stdout, NULL, _IONBF, 0);
		if (dlopen("/System/Library/Frameworks/AppKit.framework/AppKit",
		    RTLD_NOW) == NULL) {
			printf("dlopen AppKit: %s\n", dlerror());
			return (1);
		}
		ws = [objc_getClass("NSWorkspace")
		    performSelector:@selector(sharedWorkspace)];
		image = [ws performSelector:@selector(iconForFile:)
		    withObject:path];
		printf("%s: image %s\n", path.UTF8String,
		    [[image description] UTF8String]);
		/* a 256x256 RGBA bitmap, the icon drawn into it */
		rep = ((id (*)(id, SEL, void *, long, long, long, long, BOOL,
		    BOOL, id, long, long))objc_msgSend)(
		    [objc_getClass("NSBitmapImageRep") alloc],
		    @selector(initWithBitmapDataPlanes:pixelsWide:pixelsHigh:
		    bitsPerSample:samplesPerPixel:hasAlpha:isPlanar:
		    colorSpaceName:bytesPerRow:bitsPerPixel:), NULL, w, h, 8, 4,
		    YES, NO, @"NSDeviceRGBColorSpace", w * 4, 32);
		id ctx = [objc_getClass("NSGraphicsContext")
		    performSelector:@selector(graphicsContextWithBitmapImageRep:)
		    withObject:rep];
		[objc_getClass("NSGraphicsContext")
		    performSelector:@selector(setCurrentContext:) withObject:ctx];
		((void (*)(id, SEL, CGRect, CGRect, long, double))objc_msgSend)(
		    image, @selector(drawInRect:fromRect:operation:fraction:),
		    CGRectMake(0, 0, w, h), CGRectMake(0, 0, 0, 0),
		    2 /* sourceOver */, 1.0);
		[ctx performSelector:@selector(flushGraphics)];
		px = ((unsigned char *(*)(id, SEL))objc_msgSend)(rep,
		    @selector(bitmapData));
		for (y = 0; y < h; y++)
			for (x = 0; x < w; x++)
				if (px[(y * w + x) * 4 + 3] != 0)
					opaque++;
		printf("%ld of %ld pixels not transparent; centre %02x%02x%02x"
		    "%02x\n", opaque, w * h, px[(h / 2 * w + w / 2) * 4],
		    px[(h / 2 * w + w / 2) * 4 + 1],
		    px[(h / 2 * w + w / 2) * 4 + 2],
		    px[(h / 2 * w + w / 2) * 4 + 3]);
		png = ((id (*)(id, SEL, long, id))objc_msgSend)(rep,
		    @selector(representationUsingType:properties:), 4 /* PNG */,
		    @{});
		[png writeToFile:out atomically:NO];
		printf("written to %s\n", out.UTF8String);
	}
	return (0);
}
