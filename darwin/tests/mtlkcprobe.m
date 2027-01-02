/*
 * mtlkcprobe: a command buffer's kernel commands and segment list, for a few
 * shapes of command buffer (events before, between and after encoders), as
 * IOGPU leaves them at commit.  What darwin_pvgpu.c and darwin-display-host
 * know of the two comes from here.
 *
 * Build:	sh foundtest.sh mtlkcprobe
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#include <stdio.h>
#include <unistd.h>

static BOOL
get(const void *at, void *to, size_t n)
{
	/* through a pipe: a bad address is EFAULT, and device memory is fine
	 * (vm_read_overwrite takes neither) */
	static int fd[2] = {-1, -1};
	ssize_t w;

	if (fd[0] == -1 && pipe(fd) != 0)
		return (NO);
	w = write(fd[1], at, n);
	if (w <= 0)
		return (NO);
	return (read(fd[0], to, (size_t)w) == w && (size_t)w == n);
}

static void
words(const char *what, const uint32_t *w, unsigned n)
{
	printf("  %s", what);
	for (unsigned i = 0; i < n; i++)
		printf("%s%x", i % 8 == 0 ? "\n    " : " ", w[i]);
	printf("\n");
}

static void
commitAndShow(id<MTLCommandBuffer> cb, const char *what)
{
	const uint8_t *start = NULL, *cur = NULL, *end = NULL;
	const uint8_t *st;
	uint32_t kc[128], sl[64];
	uint64_t f[256];
	SEL s = sel_registerName("getCurrentKernelCommandBufferStart:current:end:");
	SEL t = sel_registerName("commandBufferStorage");

	((void (*)(id, SEL, const void *, const void *, const void *))
	    [(id)cb methodForSelector: s])(cb, s, &start, &cur, &end);
	st = ((const uint8_t *(*)(id, SEL))[(id)cb methodForSelector: t])(cb, t);
	memset(f, 0, sizeof(f));
	for (unsigned i = 0; i < 256; i += 32)
		(void)get(st + 8 * i, &f[i], 256);
	[cb commit];
	[cb waitUntilCompleted];
	printf("%s: status %lu; buffer %p, at %#lx before commit\n", what,
	    (unsigned long)cb.status, start, (unsigned long)(cur - start));
	uint32_t first = 0;
	if (get(start, kc, sizeof(kc))) {
		first = kc[1];
		printf("  header: %x %x %x %x\n", kc[0], kc[1], kc[2], kc[3]);
		for (uint32_t off = first, i = 0; off + 24 <= sizeof(kc) &&
		    i < 12; i++) {
			const uint32_t *c = &kc[off / 4];

			printf("  %#x: type %#x size %#x: %x %x %x %x\n", off,
			    c[0], c[1], c[2], c[3], c[4], c[5]);
			if (c[0] == 0 || c[1] < 8)
				break;
			off += c[1];
		}
	}
	/* the segment list: one of the storage's pointers, known by its shape */
	for (unsigned i = 0; i < 256; i++) {
		if (f[i] < 0x100000000 || (f[i] & 3) != 0 ||
		    !get((const void *)f[i], sl, sizeof(sl)))
			continue;
		if (sl[2] == 1 && (sl[3] & 0xc0000000) != 0 && sl[4] == 0) {
			printf("  storage+%#x:", 8 * i);
			words("segment list", sl, 40);
			break;
		}
	}
	fflush(stdout);
}

int
main(void)
{
	@autoreleasepool {
		void *m = dlopen("/System/Library/Frameworks/Metal.framework/Metal",
		    RTLD_NOW);
		id<MTLDevice> (*create)(void) = m == NULL ? NULL :
		    (id<MTLDevice> (*)(void))dlsym(m, "MTLCreateSystemDefaultDevice");
		id<MTLDevice> dev = create == NULL ? nil : create();
		if (dev == nil) {
			printf("no device\n");
			return (1);
		}
		id<MTLCommandQueue> q = [dev newCommandQueue];
		id<MTLSharedEvent> e = [dev newSharedEvent];
		id<MTLBuffer> b = [dev newBufferWithLength: 65536
		    options: MTLResourceStorageModeShared];
		id<MTLBuffer> b2 = [dev newBufferWithLength: 65536
		    options: MTLResourceStorageModeShared];
		void (^blit)(id<MTLCommandBuffer>) = ^(id<MTLCommandBuffer> cb) {
			id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
			[be copyFromBuffer: b sourceOffset: 0 toBuffer: b2
			    destinationOffset: 0 size: 4096];
			[be endEncoding];
		};
		id<MTLCommandBuffer> cb;

		cb = [q commandBuffer];
		commitAndShow(cb, "nothing");
		cb = [q commandBuffer];
		blit(cb);
		commitAndShow(cb, "blit");
		cb = [q commandBuffer];
		[cb encodeSignalEvent: e value: 0x11];
		commitAndShow(cb, "signal");
		cb = [q commandBuffer];
		blit(cb);
		[cb encodeSignalEvent: e value: 0x12];
		commitAndShow(cb, "blit, signal");
		cb = [q commandBuffer];
		[cb encodeWaitForEvent: e value: 0x1];
		blit(cb);
		[cb encodeSignalEvent: e value: 0x13];
		blit(cb);
		[cb encodeSignalEvent: e value: 0x14];
		[cb encodeSignalEvent: e value: 0x15];
		commitAndShow(cb, "wait, blit, signal, blit, signal, signal");
		cb = [q commandBuffer];
		blit(cb);
		commitAndShow(cb, "blit, again");
	}
	return (0);
}
