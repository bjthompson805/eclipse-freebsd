/*
 * imgwprobe LIB.metallib FUNCTION FORMAT: runs FUNCTION (a kernel taking
 * texture(0) to write and buffer(0) of four 4-component values, thread
 * g writing value g.x at (g.x, 0)) on a 4x1 texture of FORMAT (MTLPixelFormat
 * number: 115 RGBA16Float, 125 RGBA32Float, 70 RGBA8Unorm, 113 RGBA16Uint),
 * and prints what the texture holds after.  The values are 0.25, 0.5,
 * 0.75, 1.0 rotated per texel (integers 1..16 for an integer format).  For
 * the M5 encoder's 16-bit image writes (half4 data): compiled is not
 * written right.  Build: sh foundtest.sh imgwprobe (links Metal at run
 * time); run in the Apple jail as the user, in the session.
 */
#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>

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
		id dev, lib, fn, pso, q, cb, enc, td, tex, buf;
		NSError * __autoreleasing err = nil;
		unsigned long fmt;
		unsigned short h[16];
		float f[16];
		unsigned char out[4 * 16];
		int i;
		bool isint, is16;

		if (argc < 4)
			return (1);
		setvbuf(stdout, NULL, _IONBF, 0);
		dlopen("/System/Library/Frameworks/Metal.framework/Metal", RTLD_NOW);
		create = dlsym(RTLD_DEFAULT, "MTLCreateSystemDefaultDevice");
		dev = create != NULL ? create() : nil;
		if (dev == nil) {
			printf("no Metal device\n");
			return (1);
		}
		fmt = strtoul(argv[3], NULL, 0);
		isint = fmt == 113 || fmt == 123;
		is16 = strstr(argv[2], "h") != NULL || strstr(argv[2], "16") != NULL;
		lib = ((id (*)(id, SEL, id, NSError * __autoreleasing *))
		    objc_msgSend)(dev, sel_registerName("newLibraryWithURL:error:"),
		    [NSURL fileURLWithPath:@(argv[1])], &err);
		fn = ((id (*)(id, SEL, id))objc_msgSend)(lib,
		    sel_registerName("newFunctionWithName:"), @(argv[2]));
		pso = ((id (*)(id, SEL, id, NSError * __autoreleasing *))
		    objc_msgSend)(dev, sel_registerName(
		    "newComputePipelineStateWithFunction:error:"), fn, &err);
		if (pso == nil) {
			printf("pipeline: %s\n", err.description.UTF8String);
			return (1);
		}
		td = ((id (*)(id, SEL, unsigned long, unsigned long,
		    unsigned long, BOOL))objc_msgSend)(
		    objc_getClass("MTLTextureDescriptor"), sel_registerName(
		    "texture2DDescriptorWithPixelFormat:width:height:mipmapped:"),
		    fmt, 4, 1, NO);
		((void (*)(id, SEL, unsigned long))objc_msgSend)(td,
		    sel_registerName("setUsage:"), 1 | 2);	/* read, write */
		/* shared: its memory is the CPU's too, for getBytes */
		((void (*)(id, SEL, unsigned long))objc_msgSend)(td,
		    sel_registerName("setStorageMode:"), 0);
		tex = ((id (*)(id, SEL, id))objc_msgSend)(dev,
		    sel_registerName("newTextureWithDescriptor:"), td);
		for (i = 0; i < 16; i++) {
			f[i] = isint ? (float)(i + 1) : 0.25f * (float)((i % 4) + 1);
			__fp16 hv = isint ? 0 : (__fp16)f[i];
			unsigned short u = (unsigned short)(i + 1);

			memcpy(&h[i], isint ? (void *)&u : (void *)&hv, 2);
		}
		buf = ((id (*)(id, SEL, const void *, unsigned long,
		    unsigned long))objc_msgSend)(dev, sel_registerName(
		    "newBufferWithBytes:length:options:"), is16 ? (void *)h :
		    (void *)f, is16 ? sizeof(h) : sizeof(f), 0);
		printf("pipeline, texture %s, buffer %s\n",
		    tex != nil ? "made" : "NOT made",
		    buf != nil ? "made" : "NOT made");
		q = msg(dev, "newCommandQueue");
		cb = msg(q, "commandBuffer");
		enc = msg(cb, "computeCommandEncoder");
		((void (*)(id, SEL, id))objc_msgSend)(enc,
		    sel_registerName("setComputePipelineState:"), pso);
		((void (*)(id, SEL, id, unsigned long))objc_msgSend)(enc,
		    sel_registerName("setTexture:atIndex:"), tex, 0);
		((void (*)(id, SEL, id, unsigned long, unsigned long))
		    objc_msgSend)(enc, sel_registerName(
		    "setBuffer:offset:atIndex:"), buf, 0, 0);
		((void (*)(id, SEL, size3, size3))objc_msgSend)(enc,
		    sel_registerName("dispatchThreads:threadsPerThreadgroup:"),
		    (size3){4, 1, 1}, (size3){4, 1, 1});
		msg(enc, "endEncoding");
		printf("dispatch encoded\n");
		/* the texture read back through a blit into a shared buffer */
		id rb = ((id (*)(id, SEL, unsigned long, unsigned long))
		    objc_msgSend)(dev, sel_registerName(
		    "newBufferWithLength:options:"), sizeof(out), 0);
		memset(((void *(*)(id, SEL))objc_msgSend)(rb,
		    sel_registerName("contents")), 0xee, sizeof(out));
		id blit = msg(cb, "blitCommandEncoder");
		((void (*)(id, SEL, id, unsigned long, unsigned long, size3,
		    size3, id, unsigned long, unsigned long, unsigned long))
		    objc_msgSend)(blit, sel_registerName(
		    "copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:"
		    "sourceSize:toBuffer:destinationOffset:"
		    "destinationBytesPerRow:destinationBytesPerImage:"), tex, 0, 0,
		    /* (a 5th argument: texels 1..3 to offset 16, to tell the
		     * copy's fields apart in the host's dump of it) */
		    argc > 4 ? (size3){1, 0, 0} : (size3){0, 0, 0},
		    argc > 4 ? (size3){3, 1, 1} : (size3){4, 1, 1}, rb,
		    argc > 4 ? 16 : 0,
		    (fmt == 125 ? 16 : fmt == 70 ? 4 : 8) * 4,
		    (fmt == 125 ? 16 : fmt == 70 ? 4 : 8) * 4);
		msg(blit, "endEncoding");
		msg(cb, "commit");
		msg(cb, "waitUntilCompleted");
		printf("status %ld\n", ((long (*)(id, SEL))objc_msgSend)(cb,
		    sel_registerName("status")));
		memcpy(out, ((void *(*)(id, SEL))objc_msgSend)(rb,
		    sel_registerName("contents")), sizeof(out));
		for (i = 0; i < 4; i++) {
			int c;

			printf("texel %d:", i);
			for (c = 0; c < 4; c++) {
				if (fmt == 115) {
					__fp16 v;

					memcpy(&v, out + 8 * i + 2 * c, 2);
					printf(" %g", (double)v);
				} else if (fmt == 125) {
					float v;

					memcpy(&v, out + 16 * i + 4 * c, 4);
					printf(" %g", v);
				} else if (fmt == 113) {
					unsigned short v;

					memcpy(&v, out + 8 * i + 2 * c, 2);
					printf(" %u", v);
				} else
					printf(" %u", out[4 * i + c]);
			}
			printf("\n");
		}
	}
	return (0);
}
