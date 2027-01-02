/*
 * mtleventtest: MTLSharedEvent, signalled by the CPU and by the GPU, with a
 * listener.  WebGL in Safari hands each finished picture on this way: a
 * block runs when the GPU has signalled the event's value, and signals the
 * page's semaphore.
 *
 * Build:	sh foundtest.sh mtleventtest
 * Run in macOS as the logged-in user.
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#include <stdio.h>

static int failed;

static void
expect(BOOL ok, NSString *what)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what.UTF8String);
	fflush(stdout);
	failed += !ok;
}

static BOOL
arrived(dispatch_semaphore_t s)
{
	return (dispatch_semaphore_wait(s,
	    dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0);
}

static dispatch_semaphore_t
listen(id<MTLSharedEvent> e, MTLSharedEventListener *l, uint64_t value)
{
	dispatch_semaphore_t s = dispatch_semaphore_create(0);

	[e notifyListener: l atValue: value
	    block: ^(id<MTLSharedEvent> ev, uint64_t v) {
		dispatch_semaphore_signal(s);
	}];
	return (s);
}

int
main(void)
{
	@autoreleasepool {
		/* by name: the Metal here is Apple's, not Darling's */
		void *m = dlopen("/System/Library/Frameworks/Metal.framework/Metal",
		    RTLD_NOW);
		id<MTLDevice> (*create)(void) = m == NULL ? NULL :
		    (id<MTLDevice> (*)(void))dlsym(m, "MTLCreateSystemDefaultDevice");
		id<MTLDevice> dev = create == NULL ? nil : create();
		expect(dev != nil, [NSString stringWithFormat: @"device %@",
		    dev.name]);
		if (dev == nil)
			return (1);

		id<MTLCommandQueue> q = [dev newCommandQueue];
		id<MTLSharedEvent> e = [dev newSharedEvent];
		MTLSharedEventListener *l =
		    [NSClassFromString(@"MTLSharedEventListener") new];
		expect(q != nil && e != nil && l != nil,
		    [NSString stringWithFormat: @"queue, event (%@), listener",
		    NSStringFromClass([(id)e class])]);
		if (q == nil || e == nil || l == nil)
			return (1);

		dispatch_semaphore_t s = listen(e, l, 1);
		e.signaledValue = 1;
		expect(arrived(s), @"signalled by the CPU: the listener is told");

		/* by the GPU, in an otherwise empty command buffer */
		s = listen(e, l, 2);
		id<MTLCommandBuffer> cb = [q commandBuffer];
		[cb encodeSignalEvent: e value: 2];
		[cb commit];
		[cb waitUntilCompleted];
		expect(cb.status == MTLCommandBufferStatusCompleted,
		    [NSString stringWithFormat: @"command buffer, status %lu",
		    (unsigned long)cb.status]);
		expect(arrived(s), @"signalled by the GPU: the listener is told");
		expect(e.signaledValue == 2, [NSString stringWithFormat:
		    @"its value is 2: %llu", e.signaledValue]);

		/* after work, the listener asked for after the commit */
		id<MTLBuffer> b = [dev newBufferWithLength: 1 << 20
		    options: MTLResourceStorageModeShared];
		cb = [q commandBuffer];
		id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
		[be fillBuffer: b range: NSMakeRange(0, 1 << 20) value: 0x5a];
		[be endEncoding];
		[cb encodeSignalEvent: e value: 3];
		[cb commit];
		s = listen(e, l, 3);
		expect(arrived(s), @"after a fill, asked for late: told");
		expect(((uint8_t *)b.contents)[(1 << 20) - 1] == 0x5a,
		    @"and the fill is there");

		/* many in a row, as a page draws */
		int told = 0;
		for (uint64_t v = 4; v < 104; v++) {
			s = listen(e, l, v);
			cb = [q commandBuffer];
			[cb encodeSignalEvent: e value: v];
			[cb commit];
			if (!arrived(s))
				break;
			told++;
		}
		expect(told == 100, [NSString stringWithFormat:
		    @"100 in a row: %d told", told]);

		/* wait, work, signal, work, signal: all the work is done, and
		 * the first signal comes with the first work */
		id<MTLBuffer> b2 = [dev newBufferWithLength: 1 << 20
		    options: MTLResourceStorageModeShared];
		memset(b.contents, 0, 1 << 20);
		memset(b2.contents, 0, 1 << 20);
		cb = [q commandBuffer];
		[cb encodeWaitForEvent: e value: 1];
		be = [cb blitCommandEncoder];
		[be fillBuffer: b range: NSMakeRange(16, 4096) value: 0x11];
		[be endEncoding];
		[cb encodeSignalEvent: e value: 110];
		be = [cb blitCommandEncoder];
		[be fillBuffer: b2 range: NSMakeRange(0, 1 << 20) value: 0x22];
		[be endEncoding];
		[cb encodeSignalEvent: e value: 111];
		s = listen(e, l, 110);
		dispatch_semaphore_t s2 = listen(e, l, 111);
		[cb commit];
		const uint8_t *p = b.contents, *p2 = b2.contents;
		expect(arrived(s) && p[15] == 0 && p[16] == 0x11 &&
		    p[4111] == 0x11 && p[4112] == 0,
		    @"wait, fill, signal, fill, signal: the first fill, told");
		expect(arrived(s2) && p2[0] == 0x22 &&
		    p2[(1 << 20) - 1] == 0x22, @"the second fill, told");

		/* two queues, the second waiting for the first */
		id<MTLCommandBuffer> cb2 = [[dev newCommandQueue] commandBuffer];
		cb = [q commandBuffer];
		[cb encodeSignalEvent: e value: 120];
		[cb commit];
		[cb2 encodeWaitForEvent: e value: 120];
		[cb2 encodeSignalEvent: e value: 121];
		s = listen(e, l, 121);
		[cb2 commit];
		expect(arrived(s), @"two queues, one waiting for the other");

		/* several command buffers in one submit (IOGPU's method 29):
		 * their places in the queue taken first, the first committed
		 * last; WebGL's are often submitted so */
		id<MTLCommandBuffer> many[3];
		__block int nsched = 0, ndone = 0;
		dispatch_semaphore_t sd = dispatch_semaphore_create(0);
		memset(b.contents, 0, 4096);
		for (int i = 0; i < 3; i++) {
			many[i] = [q commandBuffer];
			[many[i] enqueue];
			[many[i] addScheduledHandler: ^(id<MTLCommandBuffer> c) {
				__sync_fetch_and_add(&nsched, 1);
			}];
			[many[i] addCompletedHandler: ^(id<MTLCommandBuffer> c) {
				__sync_fetch_and_add(&ndone, 1);
				dispatch_semaphore_signal(sd);
			}];
			be = [many[i] blitCommandEncoder];
			[be fillBuffer: b range: NSMakeRange(1024 * i, 1024)
			    value: (uint8_t)(0x31 + i)];
			[be endEncoding];
		}
		[many[2] commit];
		[many[1] commit];
		[many[0] commit];
		BOOL all = arrived(sd) && arrived(sd) && arrived(sd);
		expect(all && nsched == 3, [NSString stringWithFormat:
		    @"3 in one submit: %d scheduled, %d completed", nsched,
		    ndone]);
		expect(p[0] == 0x31 && p[1024] == 0x32 && p[3071] == 0x33,
		    @"and all three ran");

		/* copies: buffer to buffer, texture to texture */
		MTLTextureDescriptor *td = [NSClassFromString(
		    @"MTLTextureDescriptor") texture2DDescriptorWithPixelFormat:
		    MTLPixelFormatRGBA8Unorm width: 64 height: 64 mipmapped: NO];
		td.storageMode = MTLStorageModePrivate;
		id<MTLTexture> t1 = [dev newTextureWithDescriptor: td];
		id<MTLTexture> t2 = [dev newTextureWithDescriptor: td];
		uint32_t *w = b.contents, *w2 = b2.contents;
		for (unsigned i = 0; i < 64 * 64; i++)
			w[i] = 0xff000000 | i;
		memset(w2, 0, 1 << 20);
		cb = [q commandBuffer];
		be = [cb blitCommandEncoder];
		[be copyFromBuffer: b sourceOffset: 64 toBuffer: b2
		    destinationOffset: 65536 size: 1024];
		[be copyFromBuffer: b sourceOffset: 0 sourceBytesPerRow: 256
		    sourceBytesPerImage: 256 * 64 sourceSize: MTLSizeMake(64, 64, 1)
		    toTexture: t1 destinationSlice: 0 destinationLevel: 0
		    destinationOrigin: MTLOriginMake(0, 0, 0)];
		[be copyFromTexture: t1 sourceSlice: 0 sourceLevel: 0
		    sourceOrigin: MTLOriginMake(0, 0, 0)
		    sourceSize: MTLSizeMake(64, 64, 1) toTexture: t2
		    destinationSlice: 0 destinationLevel: 0
		    destinationOrigin: MTLOriginMake(0, 0, 0)];
		[be copyFromTexture: t1 sourceSlice: 0 sourceLevel: 0
		    sourceOrigin: MTLOriginMake(1, 2, 0)
		    sourceSize: MTLSizeMake(8, 4, 1) toTexture: t2
		    destinationSlice: 0 destinationLevel: 0
		    destinationOrigin: MTLOriginMake(20, 30, 0)];
		[be copyFromTexture: t2 sourceSlice: 0 sourceLevel: 0
		    sourceOrigin: MTLOriginMake(0, 0, 0)
		    sourceSize: MTLSizeMake(64, 64, 1) toBuffer: b2
		    destinationOffset: 0 destinationBytesPerRow: 256
		    destinationBytesPerImage: 256 * 64];
		[be endEncoding];
		[cb commit];
		[cb waitUntilCompleted];
		expect(memcmp((uint8_t *)w2 + 65536, (uint8_t *)w + 64, 1024) == 0,
		    @"copy, buffer to buffer");
		unsigned bad = 0;
		for (unsigned y = 0; y < 64; y++)
			for (unsigned x = 0; x < 64; x++) {
				BOOL in = x >= 20 && x < 28 && y >= 30 && y < 34;
				uint32_t v = in ? w[(y - 28) * 64 + x - 19] :
				    w[y * 64 + x];
				bad += w2[y * 64 + x] != v;
			}
		expect(bad == 0, [NSString stringWithFormat:
		    @"copy, texture to texture: %u pixels wrong", bad]);

		/* into the second slice and a smaller level, and out again */
		td.textureType = MTLTextureType2DArray;
		td.arrayLength = 2;
		td.mipmapLevelCount = 3;
		id<MTLTexture> t3 = [dev newTextureWithDescriptor: td];
		memset(w2, 0, 1 << 20);
		cb = [q commandBuffer];
		be = [cb blitCommandEncoder];
		[be copyFromBuffer: b sourceOffset: 0 sourceBytesPerRow: 128
		    sourceBytesPerImage: 128 * 32 sourceSize: MTLSizeMake(32, 32, 1)
		    toTexture: t3 destinationSlice: 1 destinationLevel: 1
		    destinationOrigin: MTLOriginMake(0, 0, 0)];
		[be copyFromTexture: t3 sourceSlice: 1 sourceLevel: 1
		    sourceOrigin: MTLOriginMake(0, 0, 0)
		    sourceSize: MTLSizeMake(32, 32, 1) toBuffer: b2
		    destinationOffset: 0 destinationBytesPerRow: 128
		    destinationBytesPerImage: 128 * 32];
		[be endEncoding];
		[cb commit];
		[cb waitUntilCompleted];
		expect(memcmp(w2, w, 128 * 32) == 0,
		    @"copy to slice 1, level 1 and back");

		/* the GPU waits for the CPU: known not to (replay_wait) */
		cb = [q commandBuffer];
		[cb encodeWaitForEvent: e value: 200];
		[cb encodeSignalEvent: e value: 201];
		s = listen(e, l, 201);
		[cb commit];
		usleep(100000);
		printf("note the GPU %s for a value the CPU hasn't signalled\n",
		    e.signaledValue < 200 ? "waits" : "does not wait");
		e.signaledValue = 200;
		expect(arrived(s), @"then the CPU signals it: told");
	}
	printf("%s\n", failed ? "FAIL" : "PASS");
	return (failed != 0);
}
