/*
 * readtest: a fragment function reads texels (texture2d::read, a texel
 * fetch with no sampler), on Indium.  CoreAnimation's "brim" pipelines
 * (brim_init, brim_jump, brim_outline) do, and WindowServer draws with
 * them from the first-boot screens on.
 *
 * A 64x64 BGRA8 source whose texel (x, y) is (x*4, y*4, x^y, 255); a quad
 * over the target whose fragment function writes the source's texel at its
 * own position, mirrored in x.  Then the same with a fragment function
 * that reads and also samples (a mixed read: both go through the heaps),
 * and one reading level 1 of a mipmapped source.
 *
 * Build: sh readtest.sh.  Run: ./readtest
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <string.h>

#define	W	64
#define	H	64

static int checks, failures;

static void
expect(int ok, const char *what)
{

	checks++;
	if (!ok)
		failures++;
	printf("%s: %s\n", ok ? "ok" : "FAIL", what);
}

static const char *src =
    "#include <metal_stdlib>\nusing namespace metal;\n"
    "struct V { float4 p [[position]]; };\n"
    "vertex V vs(uint vid [[vertex_id]]) {\n"
    "  V v; float2 a = float2(vid & 1, vid >> 1);\n"
    "  v.p = float4(a * 2.0 - 1.0, 0.0, 1.0);\n"
    "  return v;\n"
    "}\n"
    "fragment float4 fs(V v [[stage_in]], texture2d<float> t [[texture(0)]]) {\n"
    "  return t.read(uint2(63 - uint(v.p.x), uint(v.p.y)));\n"
    "}\n"
    /* a read and a sample of the same texture: the sample (nearest, at the
     * texel's center) gives the texel the read does, so their mean is it */
    "fragment float4 fsmix(V v [[stage_in]], texture2d<float> t [[texture(0)]],\n"
    "    sampler s [[sampler(0)]]) {\n"
    "  uint2 at = uint2(63 - uint(v.p.x), uint(v.p.y));\n"
    "  return (t.read(at) + t.sample(s, (float2(at) + 0.5) / 64.0)) * 0.5;\n"
    "}\n"
    /* level 1 (32x32), each texel over 2x2 pixels */
    "fragment float4 fslod(V v [[stage_in]], texture2d<float> t [[texture(0)]]) {\n"
    "  return t.read(uint2(uint(v.p.x) / 2, uint(v.p.y) / 2), 1);\n"
    "}\n"
    /* the same with a level the compiler can't know (1 for every pixel) */
    "fragment float4 fslodv(V v [[stage_in]], texture2d<float> t [[texture(0)]]) {\n"
    "  return t.read(uint2(uint(v.p.x) / 2, uint(v.p.y) / 2),\n"
    "      uint(v.p.x) / 64 + 1);\n"
    "}\n";

static void
texel(uint8_t *p, unsigned x, unsigned y, unsigned level)
{

	p[0] = x * 4;
	p[1] = y * 4;
	p[2] = (x ^ y) + level * 100;
	p[3] = 255;
}

static void
run(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib,
    NSString *fn, bool sampler, unsigned level, const char *what)
{
	MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
	MTLTextureDescriptor *td = [MTLTextureDescriptor
	    texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
	    width:W height:H mipmapped:level != 0];
	MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor
	    renderPassDescriptor];
	id<MTLRenderPipelineState> ps;
	id<MTLTexture> from, to;
	id<MTLCommandBuffer> cb;
	id<MTLRenderCommandEncoder> e;
	NSError *err = nil;
	static uint8_t px[W * H * 4];
	uint8_t want[4];
	unsigned x, y, l, right = 0;
	char line[320];

	td.usage = MTLTextureUsageShaderRead;
	td.storageMode = MTLStorageModeShared;
	from = [dev newTextureWithDescriptor:td];
	for (l = 0; l <= level; l++) {
		for (y = 0; y < H >> l; y++)
			for (x = 0; x < W >> l; x++)
				texel(px + (y * (W >> l) + x) * 4, x, y, l);
		[from replaceRegion:MTLRegionMake2D(0, 0, W >> l, H >> l)
		    mipmapLevel:l withBytes:px bytesPerRow:(W >> l) * 4];
	}
	if (level != 0) {
		/* the level holds what was written, whatever the read gives */
		memset(px, 0, sizeof(px));
		[from getBytes:px bytesPerRow:(W >> level) * 4
		    fromRegion:MTLRegionMake2D(0, 0, W >> level, H >> level)
		    mipmapLevel:level];
		texel(want, 5, 10, level);
		snprintf(line, sizeof(line), "%s: the source's level %u reads "
		    "back", what, level);
		expect(memcmp(px + (10 * (W >> level) + 5) * 4, want, 4) == 0,
		    line);
	}
	td.mipmapLevelCount = 1;
	td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
	to = [dev newTextureWithDescriptor:td];
	pd.vertexFunction = [lib newFunctionWithName:@"vs"];
	pd.fragmentFunction = [lib newFunctionWithName:fn];
	pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
	rp.colorAttachments[0].texture = to;
	rp.colorAttachments[0].loadAction = MTLLoadActionClear;
	rp.colorAttachments[0].storeAction = MTLStoreActionStore;
	rp.colorAttachments[0].clearColor = MTLClearColorMake(1, 0, 1, 0);
	ps = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
	if (ps == nil) {
		snprintf(line, sizeof(line), "%s: the pipeline (%s)", what,
		    err.localizedDescription.UTF8String);
		expect(0, line);
		return;
	}
	cb = [q commandBuffer];
	e = [cb renderCommandEncoderWithDescriptor:rp];
	[e setRenderPipelineState:ps];
	[e setFragmentTexture:from atIndex:0];
	if (sampler)
		[e setFragmentSamplerState:[dev newSamplerStateWithDescriptor:
		    [MTLSamplerDescriptor new]] atIndex:0];
	[e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0
	    vertexCount:4];
	[e endEncoding];
	[cb commit];
	[cb waitUntilCompleted];
	memset(px, 0, sizeof(px));
	[to getBytes:px bytesPerRow:W * 4
	    fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
	for (y = 0; y < H; y++)
		for (x = 0; x < W; x++) {
			if (level != 0)
				texel(want, x / 2, y / 2, level);
			else
				texel(want, W - 1 - x, y, 0);
			right += memcmp(px + (y * W + x) * 4, want, 4) == 0;
		}
	texel(want, level != 0 ? 5 : W - 1 - 10, level != 0 ? 10 : 20, level);
	snprintf(line, sizeof(line), "%s: %u/%u pixels (the one at 10,20: "
	    "%02x %02x %02x %02x, should be %02x %02x %02x %02x)", what,
	    right, W * H, px[(20 * W + 10) * 4], px[(20 * W + 10) * 4 + 1],
	    px[(20 * W + 10) * 4 + 2], px[(20 * W + 10) * 4 + 3], want[0],
	    want[1], want[2], want[3]);
	expect(cb.error == nil && right == W * H, line);
}

int
main(void)
{
	@autoreleasepool {
	id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
	id<MTLCommandQueue> q = [dev newCommandQueue];
	NSError *err = nil;
	id<MTLLibrary> lib = [dev newLibraryWithSource:@(src) options:nil
	    error:&err];

	setvbuf(stdout, NULL, _IONBF, 0);
	expect(lib != nil, "the shaders compile");
	if (lib == nil) {
		printf("  %s\n", err.localizedDescription.UTF8String);
		return (1);
	}
	run(dev, q, lib, @"fs", false, 0, "a read");
	run(dev, q, lib, @"fsmix", true, 0, "a read and a sample");
	run(dev, q, lib, @"fslod", false, 1, "a read of level 1");
	run(dev, q, lib, @"fslodv", false, 1, "a read of a computed level");
	printf("readtest: %d/%d passed\n", checks - failures, checks);
	return (failures != 0);
	}
}
