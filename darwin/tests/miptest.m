/*
 * miptest: -[MTLBlitCommandEncoder generateMipmapsForTexture:] on an
 * RGBA16Unorm texture, on Indium (libagx_mipmap_unorm16x4).  The Language
 * Chooser draws its wallpaper from the small levels of such a texture
 * (3840x2160, 12 levels); without them its background was black.
 *
 * A 200x90 texture (its chain has even and odd halvings: 200 100 50 25 12
 * 6 3 1 by 90 45 22 11 5 2 1 1) gets a pattern; every level is read back
 * and compared with the same filter on the CPU: per axis the lower source
 * texel and a weight in 256ths (the midpoint for an exact halving), the
 * four-texel sum rounded half up.
 *
 * Build: sh miptest.sh.  Run: ./miptest
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define	W	200
#define	H	90

/* as Indium's mip_axis (agx_metal_blit.c) */
static void
axis(uint32_t src, uint32_t dst, uint32_t *e)
{
	uint32_t i;

	for (i = 0; i < dst; i++) {
		if (src == dst) {
			e[i] = i;
			continue;
		}
		const float uv = ((float)i + 0.5f) * (float)(1.0 / (double)dst);
		const float s = uv * (float)src - 0.5f;
		uint32_t lower = (uint32_t)s;
		uint32_t weight = (uint32_t)((s - (float)lower) * 256.0f + 0.5f);

		if (weight == 256) {
			lower++;
			weight = 0;
		}
		if (lower >= src)
			lower = src - 1;
		e[i] = lower | weight << 16;
	}
}

int
main(void)
{
	@autoreleasepool {
	id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
	id<MTLCommandQueue> q = [dev newCommandQueue];
	MTLTextureDescriptor *td = [MTLTextureDescriptor
	    texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Unorm
	    width:W height:H mipmapped:YES];
	id<MTLTexture> t;
	id<MTLCommandBuffer> cb;
	id<MTLBlitCommandEncoder> be;
	uint16_t *prev, *want, *got;
	uint32_t pw = W, ph = H, w, h, x, y, c, level, ex[W], ey[H];
	int checks = 0, failures = 0;

	setvbuf(stdout, NULL, _IONBF, 0);
	td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
	td.storageMode = MTLStorageModeShared;
	t = [dev newTextureWithDescriptor:td];
	prev = malloc(W * H * 8);
	want = malloc(W * H * 8);
	got = malloc(W * H * 8);
	for (y = 0; y < H; y++)
		for (x = 0; x < W; x++)
			for (c = 0; c < 4; c++)
				prev[(y * W + x) * 4 + c] = (uint16_t)(x * 327 +
				    y * 701 + c * 16001 + (x * y) % 97 * 31);
	[t replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0
	    withBytes:prev bytesPerRow:W * 8];
	cb = [q commandBuffer];
	be = [cb blitCommandEncoder];
	[be generateMipmapsForTexture:t];
	[be endEncoding];
	[cb commit];
	[cb waitUntilCompleted];
	checks++;
	if (cb.error != nil) {
		failures++;
		printf("FAIL: the command buffer: %s\n",
		    cb.error.localizedDescription.UTF8String);
	} else
		printf("ok: generateMipmapsForTexture: on RGBA16Unorm, %lu "
		    "levels\n", (unsigned long)t.mipmapLevelCount);
	for (level = 1; level < t.mipmapLevelCount; level++) {
		unsigned bad = 0;

		w = pw > 1 ? pw / 2 : 1;
		h = ph > 1 ? ph / 2 : 1;
		axis(pw, w, ex);
		axis(ph, h, ey);
		for (y = 0; y < h; y++)
			for (x = 0; x < w; x++) {
				uint32_t x0 = ex[x] & 0xffff, wx = ex[x] >> 16 & 0xff;
				uint32_t y0 = ey[y] & 0xffff, wy = ey[y] >> 16 & 0xff;
				uint32_t x1 = x0 + (wx != 0), y1 = y0 + (wy != 0);
				uint32_t ix = 256 - wx, iy = 256 - wy;

				for (c = 0; c < 4; c++) {
					uint32_t v = prev[(y0 * pw + x0) * 4 + c] *
					    ix * iy + prev[(y0 * pw + x1) * 4 + c] *
					    wx * iy + prev[(y1 * pw + x0) * 4 + c] *
					    ix * wy + prev[(y1 * pw + x1) * 4 + c] *
					    wx * wy;

					want[(y * w + x) * 4 + c] =
					    (uint16_t)((v + 32768) >> 16);
				}
			}
		memset(got, 0xa5, w * h * 8);
		[t getBytes:got bytesPerRow:w * 8 fromRegion:MTLRegionMake2D(0,
		    0, w, h) mipmapLevel:level];
		for (x = 0; x < w * h * 4; x++)
			bad += got[x] != want[x];
		checks++;
		failures += bad != 0;
		printf("%s: level %u (%ux%u from %ux%u): %u of %u values "
		    "wrong%s", bad == 0 ? "ok" : "FAIL", level, w, h, pw, ph,
		    bad, w * h * 4, bad == 0 ? "\n" : "");
		if (bad != 0)
			printf("; the first: %#x, wanted %#x\n", got[0], want[0]);
		/* the next level is made from this one as the GPU has it */
		memcpy(prev, got, w * h * 8);
		pw = w;
		ph = h;
	}
	printf("miptest: %d/%d passed\n", checks - failures, checks);
	return (failures != 0);
	}
}
