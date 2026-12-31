/*
 * assetprobe CATALOG.car NAME OUT [SCALE]: the named image of an asset
 * catalog, unpacked by CoreUI on the CPU, with no GPU or window: its shape
 * and compression, and its pixels as they are in memory, in OUT.ppm (the
 * first three bytes of each four; 32-bit images only).  Safari's Start Page
 * pictures were in slanted strips; this tells whether they are unpacked
 * wrong or drawn wrong.  CoreUI is loaded at run time.
 * Build: sh foundtest.sh assetprobe; run in the Apple jail as the user.
 */
#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>

static void *
sym(const char *name)
{
	void *p = dlsym(RTLD_DEFAULT, name);

	if (p == NULL)
		printf("no %s\n", name);
	return (p);
}

int
main(int argc, char **argv)
{
	@autoreleasepool {
		NSError * __autoreleasing err = nil;
		id cat, named;
		void *img, *prov;
		CFDataRef data;
		size_t w, h, bpr, bpp, x, y, len;
		const uint8_t *px;
		char path[1024];
		FILE *f;

		setvbuf(stdout, NULL, _IONBF, 0);
		if (argc < 4) {
			printf("usage: assetprobe CATALOG.car NAME OUT [SCALE]\n");
			return (2);
		}
		if (dlopen("/System/Library/PrivateFrameworks/CoreUI.framework/"
		    "CoreUI", RTLD_NOW) == NULL ||
		    dlopen("/System/Library/Frameworks/CoreGraphics.framework/"
		    "CoreGraphics", RTLD_NOW) == NULL) {
			printf("dlopen: %s\n", dlerror());
			return (1);
		}
		cat = ((id (*)(id, SEL, id, NSError * __autoreleasing *))
		    objc_msgSend)([objc_getClass("CUICatalog") alloc],
		    sel_registerName("initWithURL:error:"),
		    [NSURL fileURLWithPath:@(argv[1])], &err);
		if (cat == nil) {
			printf("no catalog: %s\n", err.description.UTF8String);
			return (1);
		}
		named = ((id (*)(id, SEL, id, double))objc_msgSend)(cat,
		    sel_registerName("imageWithName:scaleFactor:"),
		    @(argv[2]), argc > 4 ? atof(argv[4]) : 2.0);
		printf("%s: %s\n", argv[2], [[named description] UTF8String]);
		if (named == nil)
			return (1);
		img = ((void *(*)(id, SEL))objc_msgSend)(named,
		    sel_registerName("image"));
		if (img == NULL) {
			printf("no CGImage\n");
			return (1);
		}
		w = ((size_t (*)(void *))sym("CGImageGetWidth"))(img);
		h = ((size_t (*)(void *))sym("CGImageGetHeight"))(img);
		bpr = ((size_t (*)(void *))sym("CGImageGetBytesPerRow"))(img);
		bpp = ((size_t (*)(void *))sym("CGImageGetBitsPerPixel"))(img);
		prov = ((void *(*)(void *))sym("CGImageGetDataProvider"))(img);
		data = ((CFDataRef (*)(void *))sym("CGDataProviderCopyData"))(
		    prov);
		len = data != NULL ? CFDataGetLength(data) : 0;
		printf("%zux%zu, %zu bits a pixel, %zu bytes a row, %zu bytes\n",
		    w, h, bpp, bpr, len);
		if (bpp != 32 || len < bpr * (h - 1) + w * 4)
			return (1);
		px = CFDataGetBytePtr(data);
		snprintf(path, sizeof(path), "%s.ppm", argv[3]);
		if ((f = fopen(path, "w")) == NULL) {
			perror(path);
			return (1);
		}
		fprintf(f, "P6\n%zu %zu\n255\n", w, h);
		for (y = 0; y < h; y++)
			for (x = 0; x < w; x++)
				fwrite(px + y * bpr + x * 4, 1, 3, f);
		fclose(f);
		printf("written to %s\n", path);
	}
	return (0);
}
