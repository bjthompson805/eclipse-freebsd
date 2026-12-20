/*
 * isprobe [APP ...]: each app's icon as the Dock asks IconServices for it
 * (-[ISIcon initWithURL:], +[ISImageDescriptor imageDescriptorWithSize:
 * scale:], -[ISIcon prepareImageForDescriptor:], -[ISIcon
 * CGImageForImageDescriptor:]) at the Dock's sizes, with the image's size,
 * format and how many of its pixels aren't transparent.  The Dock's icons
 * came out empty, its own cache holding the generic app template.
 * IconServices is loaded at run time.  Build: sh foundtest.sh isprobe (then
 * link with CoreGraphics); run in the Apple jail as the user, in the
 * session (launchctl asuser).
 */
#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <CoreGraphics/CoreGraphics.h>
#include <dlfcn.h>
#include <stdio.h>

static long
opaque(CGImageRef img, uint32_t *centre, const char *dump)
{
	size_t w = CGImageGetWidth(img), h = CGImageGetHeight(img), i;
	CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
	uint32_t *px = calloc(w * h, 4);
	CGContextRef c = CGBitmapContextCreate(px, w, h, 8, w * 4, cs,
	    kCGImageAlphaPremultipliedLast);
	long n = 0;

	CGContextDrawImage(c, CGRectMake(0, 0, w, h), img);
	for (i = 0; i < w * h; i++)
		n += (px[i] >> 24) != 0;
	*centre = px[h / 2 * w + w / 2];
	/* the pixels drawn, as raw RGBA8 (w x h) */
	FILE *f = fopen(dump, "w");

	if (f != NULL) {
		fwrite(px, 4, w * h, f);
		fclose(f);
	}
	CGContextRelease(c);
	CGColorSpaceRelease(cs);
	free(px);
	return (n);
}

int
main(int argc, char **argv)
{
	@autoreleasepool {
		static double sizes[][2] = {
			{ 32, 2 }, { 64, 2 }, { 128, 2 }, { 256, 1 }, { 512, 2 },
		};
		Class icls, dcls;
		int a, s;

		setvbuf(stdout, NULL, _IONBF, 0);
		if (dlopen("/System/Library/PrivateFrameworks/IconServices."
		    "framework/IconServices", RTLD_NOW) == NULL) {
			printf("dlopen IconServices: %s\n", dlerror());
			return (1);
		}
		icls = objc_getClass("ISIcon");
		dcls = objc_getClass("ISImageDescriptor");
		if (getenv("ISLIST") != NULL) {
			/* the descriptor's and the icon's methods, to call */
			Class cl[] = { object_getClass((id)dcls), dcls,
			    icls };
			unsigned k, n, i;

			for (k = 0; k < 3; k++) {
				Method *m = class_copyMethodList(cl[k], &n);

				for (i = 0; i < n; i++)
					printf("%s%s %s\n", k == 0 ? "+" : "-",
					    k == 2 ? " ISIcon" : "",
					    sel_getName(method_getName(m[i])));
				free(m);
			}
			return (0);
		}
		for (a = 1; a < (argc > 1 ? argc : 2); a++) {
			NSString *path = argc > 1 ? @(argv[a]) :
			    @"/System/Applications/App Store.app";
			id icon = ((id (*)(id, SEL, id))objc_msgSend)(
			    [icls alloc], sel_registerName("initWithURL:"),
			    [NSURL fileURLWithPath:path]);

			printf("%s: %s\n", path.UTF8String,
			    [[icon description] UTF8String]);
			/* ISSIZE=POINTS: that size alone, at 2x (one not
			 * asked for before makes the agent render it) */
			const char *one = getenv("ISSIZE");

			for (s = 0; s < (int)(sizeof(sizes) / sizeof(sizes[0]));
			    s++) {
				if (one != NULL) {
					if (s > 0)
						break;
					sizes[0][0] = atof(one);
					sizes[0][1] = 2;
				}
				id d = ((id (*)(id, SEL, CGSize, double))
				    objc_msgSend)([dcls alloc], sel_registerName(
				    "initWithSize:scale:"),
				    CGSizeMake(sizes[s][0], sizes[s][0]),
				    sizes[s][1]);
				CGImageRef img;
				uint32_t centre = 0;
				char dump[256];

				snprintf(dump, sizeof(dump),
				    "/private/tmp/is-%d-%g-%g.rgba", a,
				    sizes[s][0], sizes[s][1]);

				((void (*)(id, SEL, id))objc_msgSend)(icon,
				    sel_registerName(
				    "prepareImageForDescriptor:"), d);
				img = ((CGImageRef (*)(id, SEL, id))
				    objc_msgSend)(icon, sel_registerName(
				    "CGImageForImageDescriptor:"), d);
				if (img == NULL) {
					printf("  %gpt@%gx: no image\n",
					    sizes[s][0], sizes[s][1]);
					continue;
				}
				printf("  %gpt@%gx: %zux%zu, %zu bits per pixel, "
				    "bitmap info %#x: %ld of %zu not "
				    "transparent, centre %08x\n", sizes[s][0],
				    sizes[s][1], CGImageGetWidth(img),
				    CGImageGetHeight(img),
				    CGImageGetBitsPerPixel(img),
				    CGImageGetBitmapInfo(img),
				    opaque(img, &centre, dump),
				    CGImageGetWidth(img) * CGImageGetHeight(img),
				    centre);
			}
		}
	}
	return (0);
}
