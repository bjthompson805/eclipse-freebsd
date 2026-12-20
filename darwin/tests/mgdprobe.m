/*
 * mgdprobe [STORAGE [LEVELS]]: a 256x256 RGBA16Float texture of LEVELS
 * levels (default 6) and storage mode STORAGE (default 1, managed), level 0
 * filled with -replaceRegion:, then copied by a blit into a shared buffer
 * and compared.  WindowServer's textures of the Dock's icons are such
 * (managed, 6 levels) and reached the host all zero.
 * Build: sh foundtest.sh mgdprobe (links Metal at run time); run in the
 * Apple jail as the user, in the session.
 */
#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define	N	256

typedef struct { unsigned long x, y, z; } size3;
typedef struct { size3 origin, size; } region;

static id
msg(id o, const char *sel)
{
	return ((id (*)(id, SEL))objc_msgSend)(o, sel_registerName(sel));
}

int
main(int argc, char **argv)
{
	@autoreleasepool {
		id (*create)(void);
		id dev, q, cb, td, tex, rb, blit;
		unsigned long storage, levels;
		static uint16_t in[N * N * 4];
		const uint16_t *out;
		size_t i, same = 0, nonzero = 0;

		setvbuf(stdout, NULL, _IONBF, 0);
		storage = argc > 1 ? strtoul(argv[1], NULL, 0) : 1;
		levels = argc > 2 ? strtoul(argv[2], NULL, 0) : 6;
		dlopen("/System/Library/Frameworks/Metal.framework/Metal", RTLD_NOW);
		create = dlsym(RTLD_DEFAULT, "MTLCreateSystemDefaultDevice");
		dev = create != NULL ? create() : nil;
		if (dev == nil) {
			printf("no Metal device\n");
			return (1);
		}
		td = ((id (*)(id, SEL, unsigned long, unsigned long,
		    unsigned long, BOOL))objc_msgSend)(
		    objc_getClass("MTLTextureDescriptor"), sel_registerName(
		    "texture2DDescriptorWithPixelFormat:width:height:mipmapped:"),
		    115, N, N, levels > 1);
		((void (*)(id, SEL, unsigned long))objc_msgSend)(td,
		    sel_registerName("setMipmapLevelCount:"), levels);
		((void (*)(id, SEL, unsigned long))objc_msgSend)(td,
		    sel_registerName("setUsage:"), 1);	/* shader read */
		((void (*)(id, SEL, unsigned long))objc_msgSend)(td,
		    sel_registerName("setStorageMode:"), storage);
		tex = ((id (*)(id, SEL, id))objc_msgSend)(dev,
		    sel_registerName("newTextureWithDescriptor:"), td);
		if (tex == nil) {
			printf("texture not made\n");
			return (1);
		}
		for (i = 0; i < N * N * 4; i++) {
			__fp16 h = (__fp16)((float)((i * 37) % 251) / 251.0f + 0.01f);

			memcpy(&in[i], &h, 2);
		}
		((void (*)(id, SEL, region, unsigned long, const void *,
		    unsigned long))objc_msgSend)(tex, sel_registerName(
		    "replaceRegion:mipmapLevel:withBytes:bytesPerRow:"),
		    (region){{0, 0, 0}, {N, N, 1}}, 0, in, N * 8);
		printf("storage %lu, %lu levels: replaced level 0\n", storage,
		    levels);
		rb = ((id (*)(id, SEL, unsigned long, unsigned long))
		    objc_msgSend)(dev, sel_registerName(
		    "newBufferWithLength:options:"), sizeof(in), 0);
		q = msg(dev, "newCommandQueue");
		cb = msg(q, "commandBuffer");
		blit = msg(cb, "blitCommandEncoder");
		((void (*)(id, SEL, id, unsigned long, unsigned long, size3,
		    size3, id, unsigned long, unsigned long, unsigned long))
		    objc_msgSend)(blit, sel_registerName(
		    "copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:"
		    "sourceSize:toBuffer:destinationOffset:"
		    "destinationBytesPerRow:destinationBytesPerImage:"), tex, 0, 0,
		    (size3){0, 0, 0}, (size3){N, N, 1}, rb, 0, N * 8,
		    sizeof(in));
		msg(blit, "endEncoding");
		msg(cb, "commit");
		msg(cb, "waitUntilCompleted");
		printf("status %ld\n", ((long (*)(id, SEL))objc_msgSend)(cb,
		    sel_registerName("status")));
		out = ((const void *(*)(id, SEL))objc_msgSend)(rb,
		    sel_registerName("contents"));
		for (i = 0; i < N * N * 4; i++) {
			same += out[i] == in[i];
			nonzero += out[i] != 0;
		}
		printf("%zu of %zu the same, %zu not zero (%s)\n", same,
		    (size_t)N * N * 4, nonzero,
		    same == (size_t)N * N * 4 ? "RIGHT" : "WRONG");
	}
	return (0);
}
