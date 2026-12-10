/*
 * imgtest: image decoding through AppKit and CoreGraphics (cocotron Onyx2D):
 * an .icns file (WoW's icon by default, or argv[1]), its TIFF
 * representation decoded again, and a TIFF written and read back through
 * CGImageSource. WoW crashed (SIGBUS) in Onyx2D's TIFF reader, in libtiff's
 * TIFFClientOpen map-file callback.
 */
#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#include <stdio.h>

static int passed, failed;

static void
expect(int ok, const char *what)
{
	printf("%s: %s\n", ok ? "ok" : "FAIL", what);
	fflush(stdout);
	if (ok)
		passed++;
	else
		failed++;
}

/* Decodes TIFF bytes with CGImageSource; the image's width, or 0. */
static size_t
decode_tiff(NSData *tiff)
{
	CGImageSourceRef src = CGImageSourceCreateWithData((__bridge CFDataRef)tiff, NULL);
	size_t w = 0;

	if (src == NULL)
		return 0;
	if (CGImageSourceGetCount(src) > 0) {
		CGImageRef img = CGImageSourceCreateImageAtIndex(src, 0, NULL);
		if (img != NULL) {
			w = CGImageGetWidth(img);
			CGImageRelease(img);
		}
	}
	CFRelease(src);
	return w;
}

int
main(int argc, char **argv)
{
	@autoreleasepool {
		NSString *path = argc > 1 ? @(argv[1]) :
		    [NSHomeDirectory() stringByAppendingPathComponent:
		    @"Games/wow/mac-root/_forever_/World of Warcraft.app/Contents/Resources/wow.icns"];

		/* a TIFF made here: 8x4 RGBA, written by NSBitmapImageRep */
		NSBitmapImageRep *rep = [[NSBitmapImageRep alloc]
		    initWithBitmapDataPlanes:NULL pixelsWide:8 pixelsHigh:4
		    bitsPerSample:8 samplesPerPixel:4 hasAlpha:YES isPlanar:NO
		    colorSpaceName:NSDeviceRGBColorSpace bytesPerRow:32 bitsPerPixel:32];
		memset([rep bitmapData], 0x80, 32 * 4);
		NSData *tiff = [rep TIFFRepresentation];
		expect(tiff != nil && [tiff length] > 8, "NSBitmapImageRep TIFFRepresentation");
		expect(decode_tiff(tiff) == 8, "CGImageSource decodes that TIFF (width 8)");
		NSBitmapImageRep *back = [NSBitmapImageRep imageRepWithData:tiff];
		expect(back != nil && [back pixelsWide] == 8, "NSBitmapImageRep reads it back");

		/* the icon, as WoW loads it */
		NSImage *icon = [[NSImage alloc] initWithContentsOfFile:path];
		expect(icon != nil, "NSImage loads the .icns");
		NSData *itiff = [icon TIFFRepresentation];
		expect(itiff != nil, "icon TIFFRepresentation");
		expect(itiff != nil && decode_tiff(itiff) > 0, "icon's TIFF decodes");
		[NSApplication sharedApplication];
		[NSApp setApplicationIconImage:icon];
		expect(1, "setApplicationIconImage: returned");
	}
	printf("imgtest: %d passed, %d failed\n", passed, failed);
	return (failed != 0);
}
