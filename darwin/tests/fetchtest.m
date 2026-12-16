/*
 * fetchtest: a fragment function reads the render target ([[color(0)]] as
 * an input: framebuffer fetch, Metal's programmable blending), on Indium.
 * CoreAnimation's pipelines do when the device says
 * IsFramebufferReadSupported (WindowServer's glass panel).
 *
 * A pass cleared to (0.25, 0.5, 0.75, 1); a quad over the left half whose
 * fragment function returns the target's value with red and blue swapped,
 * then the same quad over the left quarter: that one reads what the first
 * wrote and swaps it back.  With a BGRA8Unorm and an RGBA16Float target,
 * and with a second color attachment the pipeline doesn't write, as
 * CoreAnimation's passes have.
 *
 * Build: sh fetchtest.sh.  Run: ./fetchtest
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
    "vertex V vs(uint vid [[vertex_id]], constant float4 *q [[buffer(0)]]) {\n"
    "  V v; float2 a = float2(vid & 1, vid >> 1);\n"
    "  v.p = float4(mix(q[0].xy, q[0].zw, a), 0.0, 1.0);\n"
    "  return v;\n"
    "}\n"
    "fragment half4 fs(V v [[stage_in]], half4 d [[color(0)]]) {\n"
    "  return d.bgra;\n"
    "}\n"
    /* the same, discarding the top quarter's fragments (CoreAnimation's
     * A2Xghfc discards and reads) */
    "fragment half4 fsk(V v [[stage_in]], half4 d [[color(0)]]) {\n"
    "  if (v.p.y < 16.0) discard_fragment();\n"
    "  return d.bgra;\n"
    "}\n";

static void
quad(id<MTLRenderCommandEncoder> e, id<MTLDevice> dev, float x0, float x1)
{
	float q[4] = { x0, -1, x1, 1 };
	id<MTLBuffer> buf = [dev newBufferWithBytes:q length:sizeof(q)
	    options:MTLResourceStorageModeShared];

	[e setVertexBuffer:buf offset:0 atIndex:0];
	[e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0
	    vertexCount:4];
}

static void
run(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib,
    MTLPixelFormat fmt, bool two, bool kill, const char *what)
{
	/* a pixel as cleared and with red and blue swapped */
	static const uint8_t bgra[2][4] = {
		{ 191, 128, 64, 255 }, { 64, 128, 191, 255 }
	};
	static const uint16_t half[2][4] = {
		{ 0x3400, 0x3800, 0x3a00, 0x3c00 },
		{ 0x3a00, 0x3800, 0x3400, 0x3c00 }
	};
	const bool wide = fmt == MTLPixelFormatRGBA16Float;
	const size_t bpp = wide ? 8 : 4;
	const void *pixel[2] = {
		wide ? (const void *)half[0] : (const void *)bgra[0],
		wide ? (const void *)half[1] : (const void *)bgra[1]
	};
	MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
	MTLTextureDescriptor *td = [MTLTextureDescriptor
	    texture2DDescriptorWithPixelFormat:fmt width:W height:H
	    mipmapped:NO];
	MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor
	    renderPassDescriptor];
	id<MTLRenderPipelineState> ps;
	id<MTLTexture> t, t1 = nil;
	id<MTLCommandBuffer> cb;
	id<MTLRenderCommandEncoder> e;
	NSError *err = nil;
	static uint8_t px[W * H * 8];
	unsigned x, y, back = 0, swapped = 0, clear = 0;
	const uint8_t *p;
	char line[320];

	td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
	td.storageMode = MTLStorageModeShared;
	t = [dev newTextureWithDescriptor:td];
	pd.vertexFunction = [lib newFunctionWithName:@"vs"];
	pd.fragmentFunction = [lib newFunctionWithName:kill ? @"fsk" : @"fs"];
	pd.colorAttachments[0].pixelFormat = fmt;
	rp.colorAttachments[0].texture = t;
	rp.colorAttachments[0].loadAction = MTLLoadActionClear;
	rp.colorAttachments[0].storeAction = MTLStoreActionStore;
	rp.colorAttachments[0].clearColor = MTLClearColorMake(0.25, 0.5, 0.75,
	    1);
	if (two) {
		MTLTextureDescriptor *t1d = [MTLTextureDescriptor
		    texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
		    width:W height:H mipmapped:NO];

		t1d.usage = MTLTextureUsageRenderTarget;
		t1d.storageMode = MTLStorageModePrivate;
		t1 = [dev newTextureWithDescriptor:t1d];
		pd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
		pd.colorAttachments[1].writeMask = MTLColorWriteMaskNone;
		rp.colorAttachments[1].texture = t1;
		rp.colorAttachments[1].loadAction = MTLLoadActionDontCare;
		rp.colorAttachments[1].storeAction = MTLStoreActionDontCare;
	}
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
	quad(e, dev, -1, 0);		/* the left half, swapped */
	quad(e, dev, -1, -0.5);		/* the left quarter, swapped back */
	[e endEncoding];
	[cb commit];
	[cb waitUntilCompleted];
	memset(px, 0, sizeof(px));
	[t getBytes:px bytesPerRow:W * bpp
	    fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
	for (y = 0; y < H; y++)
		for (x = 0; x < W; x++) {
			p = px + (y * W + x) * bpp;
			if (kill && y < 16)	/* discarded: as cleared */
				*(x < W / 4 ? &back : x < W / 2 ? &swapped :
				    &clear) += memcmp(p, pixel[0], bpp) == 0;
			else if (x < W / 4)
				back += memcmp(p, pixel[0], bpp) == 0;
			else if (x < W / 2)
				swapped += memcmp(p, pixel[1], bpp) == 0;
			else
				clear += memcmp(p, pixel[0], bpp) == 0;
		}
	p = px + (8 * W + W / 4 + 4) * bpp;
	snprintf(line, sizeof(line), "%s: read once = swapped %u/%u, read "
	    "twice = as cleared %u/%u, not drawn %u/%u (a swapped pixel: "
	    "%02x %02x %02x %02x %02x %02x %02x %02x)", what, swapped,
	    W * H / 4, back, W * H / 4, clear, W * H / 2, p[0], p[1], p[2],
	    p[3], p[4], p[5], p[6], p[7]);
	expect(cb.error == nil && swapped == W * H / 4 && back == W * H / 4 &&
	    clear == W * H / 2, line);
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
	run(dev, q, lib, MTLPixelFormatBGRA8Unorm, false, false, "BGRA8");
	run(dev, q, lib, MTLPixelFormatRGBA16Float, false, false,
	    "RGBA16Float");
	run(dev, q, lib, MTLPixelFormatBGRA8Unorm, true, false,
	    "BGRA8 + an unwritten RGBA16Float");
	run(dev, q, lib, MTLPixelFormatRGBA16Float, true, false,
	    "RGBA16Float + an unwritten RGBA16Float");
	run(dev, q, lib, MTLPixelFormatBGRA8Unorm, false, true,
	    "BGRA8, the top quarter discarded");
	run(dev, q, lib, MTLPixelFormatBGRA8Unorm, true, true,
	    "BGRA8 + an unwritten RGBA16Float, the top quarter discarded");
	printf("fetchtest: %d/%d passed\n", checks - failures, checks);
	return (failures != 0);
	}
}
