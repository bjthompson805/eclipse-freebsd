/*
 * iconfresh POINTS OUT.ppm APP-ID...: the icons of applications, by bundle
 * identifier, rendered by IconServices (on the GPU, in iconservicesagent) at
 * POINTS x POINTS, twice that in pixels, side by side on white.  IconServices
 * keeps what it has rendered for good (research/probes/iconstore.py shows
 * it): an icon that was drawn wrong once stays wrong.  Here the kept ones are
 * ignored, which tests today's rendering.
 * Build: sh foundtest.sh iconfresh; run in the Apple jail as the user, in
 * the session.
 */
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* (declared, so that ARC knows an init when it sees one) */
@interface NSObject (IconServices)
- (id)initWithBundleIdentifier:(NSString *)name;
- (id)initWithSize:(CGSize)size scale:(double)scale;
- (void)setIgnoreCache:(BOOL)ignore;
- (id)prepareImageForDescriptor:(id)desc;
- (CGImageRef)CGImage;
- (BOOL)placeholder;
@end

int
main(int argc, char **argv)
{
	@autoreleasepool {
	void *cg;
	CGColorSpaceRef (*space)(void);
	CGContextRef (*create)(void *, size_t, size_t, size_t, size_t,
	    CGColorSpaceRef, uint32_t);
	void (*draw)(CGContextRef, CGRect, CGImageRef);
	size_t (*width)(CGImageRef);
	double pts;
	size_t w, n, i, W;
	unsigned char *px;
	FILE *f;

	if (argc < 4)
		return (2);
	pts = atof(argv[1]);
	n = argc - 3;
	w = (size_t)(pts * 2);
	W = n * (w + 4);
	if (dlopen("/System/Library/PrivateFrameworks/IconServices.framework/"
	    "IconServices", RTLD_NOW) == NULL || (cg = dlopen("/System/Library/"
	    "Frameworks/CoreGraphics.framework/CoreGraphics", RTLD_NOW)) ==
	    NULL) {
		printf("%s\n", dlerror());
		return (1);
	}
	space = dlsym(cg, "CGColorSpaceCreateDeviceRGB");
	create = dlsym(cg, "CGBitmapContextCreate");
	draw = dlsym(cg, "CGContextDrawImage");
	width = dlsym(cg, "CGImageGetWidth");
	px = malloc(W * w * 4);
	memset(px, 0xff, W * w * 4);
	CGContextRef ctx = create(px, W, w, 8, W * 4, space(),
	    5 /* kCGImageAlphaNoneSkipLast */);
	for (i = 0; i < n; i++) {
		id icon = [[objc_getClass("ISIcon") alloc]
		    initWithBundleIdentifier:@(argv[i + 3])];
		id desc = [[objc_getClass("ISImageDescriptor") alloc]
		    initWithSize:CGSizeMake(pts, pts) scale:2.0];
		[desc setIgnoreCache:YES];
		__attribute__((objc_precise_lifetime)) id image =
		    [icon prepareImageForDescriptor:desc];
		CGImageRef cgi = [image CGImage];

		if (cgi == NULL) {
			printf("%s: no image\n", argv[i + 3]);
			continue;
		}
		if (width(cgi) != w)
			printf("%s: %zu pixels wide\n", argv[i + 3],
			    width(cgi));
		if ([image placeholder])
			printf("%s: a placeholder\n", argv[i + 3]);
		draw(ctx, CGRectMake(i * (w + 4), 0, w, w), cgi);
	}
	if ((f = fopen(argv[2], "w")) == NULL) {
		perror(argv[2]);
		return (1);
	}
	fprintf(f, "P6 %zu %zu 255\n", W, w);
	for (i = 0; i < W * w; i++)
		fwrite(px + i * 4, 1, 3, f);
	fclose(f);
	printf("%zu icons of %zu pixels\n", n, w);
	}
	return (0);
}
