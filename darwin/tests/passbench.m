/*
 * passbench: what a render pass costs.  One command buffer with 1, 10 and 40
 * passes that only clear, on a small and on a large texture: the median time
 * from commit to completion of 30 each.  The time a pass adds on the small
 * texture is the fixed cost of a pass; the rest is its pixels.
 *
 * Build: sh foundtest.sh passbench Metal; run in the Apple jail.
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static int
cmp(const void *a, const void *b)
{
	double x = *(const double *)a, y = *(const double *)b;

	return (x < y ? -1 : x > y);
}

static double
passes(id<MTLDevice> dev, id<MTLCommandQueue> q, NSUInteger side, int n)
{
	double t[30];
	id<MTLTexture> tex[2];

	MTLTextureDescriptor *td = [MTLTextureDescriptor
	    texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
	    width:side height:side mipmapped:NO];
	td.usage = MTLTextureUsageRenderTarget;
	td.storageMode = MTLStorageModePrivate;
	tex[0] = [dev newTextureWithDescriptor:td];
	tex[1] = [dev newTextureWithDescriptor:td];
	for (int i = 0; i < 30; i++) {
		@autoreleasepool {
			id<MTLCommandBuffer> cb = [q commandBuffer];
			uint64_t t0;

			for (int p = 0; p < n; p++) {
				MTLRenderPassDescriptor *rd =
				    [MTLRenderPassDescriptor renderPassDescriptor];

				rd.colorAttachments[0].texture = tex[p & 1];
				rd.colorAttachments[0].loadAction = MTLLoadActionClear;
				rd.colorAttachments[0].storeAction = MTLStoreActionStore;
				[[cb renderCommandEncoderWithDescriptor:rd] endEncoding];
			}
			t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
			[cb commit];
			[cb waitUntilCompleted];
			t[i] = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1e6;
		}
	}
	qsort(t, 30, sizeof(t[0]), cmp);
	return (t[15]);
}

int
main(void)
{
	@autoreleasepool {
		id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
		id<MTLCommandQueue> q = [dev newCommandQueue];
		const NSUInteger sides[] = { 32, 64, 128, 256, 512, 1024,
		    2048, 64, 512, 2048 };

		for (int s = 0; s < 10; s++) {
			double a = passes(dev, q, sides[s], 1);
			double b = passes(dev, q, sides[s], 10);
			double c = passes(dev, q, sides[s], 40);

			printf("%4lu square: 1 pass %.2f ms, 10 %.2f ms, "
			    "40 %.2f ms: %.3f ms for each more pass\n",
			    (unsigned long)sides[s], a, b, c, (c - b) / 30);
		}
	}
	return (0);
}
