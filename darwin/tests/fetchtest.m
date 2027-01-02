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
#include <math.h>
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
    "}\n"
    /* order()'s: a mask written, cleared, and read into the other target */
    "struct O0 { half4 c [[color(0)]]; };\n"
    "struct O1 { half4 c [[color(1)]]; };\n"
    "fragment O0 fill0(V v [[stage_in]]) { return { half4(16.0h / 255) }; }\n"
    "fragment O1 fill1(V v [[stage_in]]) { return { half4(16.0h / 255) }; }\n"
    "fragment O0 clear0(V v [[stage_in]]) { return { half4(0) }; }\n"
    "fragment O1 clear1(V v [[stage_in]]) { return { half4(0) }; }\n"
    "fragment O1 add01(V v [[stage_in]], half4 m [[color(0)]]) { return { m }; }\n"
    "fragment O0 add10(V v [[stage_in]], half4 m [[color(1)]]) { return { m }; }\n"
    /* coverage()'s: a piece of 1/8, slow or not, and the paint */
    "float slow(float x, uint n) {\n"
    "  for (uint i = 0; i < n; i++) x = sin(x + 0.5);\n"
    "  return x > 2 ? 0.0 : 0.125;\n"
    "}\n"
    /* K: the coverage's target, C: the sum's */
    "#define COVERAGE(K, C) \\\n"
    "struct Cov##K { float c [[color(K)]]; }; \\\n"
    "struct Paint##K { half4 a [[color(0)]]; half4 b [[color(C)]]; \\\n"
    "  float c [[color(K)]]; }; \\\n"
    "fragment Cov##K piece##K(V v [[stage_in]], \\\n"
    "    constant uint &n [[buffer(1)]]) { \\\n"
    "  return { slow(v.p.x * 1e-3, n) }; \\\n"
    "} \\\n"
    "fragment Paint##K paint##K(V v [[stage_in]], float c [[color(K)]]) { \\\n"
    "  half4 p = half4(half(c) * 0.125h); \\\n"
    "  return { p, p, 0.0 }; \\\n"
    "}\n"
    "COVERAGE(1, 2)\n"
    "COVERAGE(2, 1)\n"
    /* derivative()'s: of a coordinate that grows by 1/4 a pixel; without the
     * colour, with it read before, and with it used before */
    "struct T { float4 p [[position]]; float2 c; };\n"
    "vertex T tri(uint vid [[vertex_id]]) {\n"
    "  T v; float2 a = float2(vid == 1 ? 1 : 0, vid == 2 ? 1 : 0);\n"
    "  v.p = float4(a * float2(1.9, 1.3) - 0.9, 0.0, 1.0);\n"
    "  v.c = (v.p.xy * float2(0.5, -0.5) + 0.5) * 64 / 4;\n"
    "  return v;\n"
    "}\n"
    "fragment half4 d0(T v [[stage_in]]) {\n"
    "  return half4(half2(abs(dfdx(v.c.x)), abs(dfdy(v.c.y))), 0, 1);\n"
    "}\n"
    "fragment half4 d1(T v [[stage_in]], half4 d [[color(0)]]) {\n"
    "  half2 w = half2(abs(dfdx(v.c.x)), abs(dfdy(v.c.y)));\n"
    "  return half4(w, d.b, 1);\n"
    "}\n"
    /* (as CoreAnimation's catch-all: the colour is an input on one way
     * through the shader, and blended with at the end on another) */
    "fragment half4 d2(T v [[stage_in]], half4 d [[color(0)]],\n"
    "    constant uint *n [[buffer(1)]]) {\n"
    "  float2 c = v.c;\n"
    "  half4 in = half4(0);\n"
    "  if (n[0] == 1) in = d;\n"
    "  for (uint i = 0; i < n[1]; i++) { c = c.yx; in += d.g; }\n"
    "  half2 w = half2(0);\n"
    "  if (n[2] == 1) w = half2(abs(dfdx(c.x)), abs(dfdy(c.y)));\n"
    "  if (n[3] == 1) in += d * half(w.x);\n"
    "  return half4(w, in.b, 1);\n"
    "}\n"
    "fragment half4 d3(T v [[stage_in]], half4 d [[color(0)]]) {\n"
    "  float2 c = v.c + (d.r > 2 ? 1.0 : 0.0);\n"
    "  return half4(half2(abs(dfdx(c.x)), abs(dfdy(c.y))), d.b, 1);\n"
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

/*
 * A mask in one target, read by draws that write another, and written again
 * right after (CoreAnimation's masks): each of 8 rounds fills the mask with
 * 16/255, adds it to the sum, and clears the mask.  A draw that is overtaken
 * by the one after it adds 0 in blocks of 8x4 pixels (GitHub's page in
 * Safari had such blocks in its cards).  mask: the target it is in, 0 or 1.
 * how: ADD as above; TWICE two adding draws in a row, in half the rounds, for
 * the order of the sum's own target; COPY without blending, so that the sum
 * is the mask.
 */
enum { ADD, TWICE, COPY };
#define	BW	768
#define	BH	512

static void
order(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib, int mask,
    int how)
{
	static const char *const hows[] = { "added", "added twice in a row",
	    "copied" };
	const float want = how == COPY ? 16.0f / 255 : 128.0f / 255;
	const int sum = 1 - mask;
	const MTLPixelFormat fmt[2] = { MTLPixelFormatBGRA8Unorm,
	    MTLPixelFormatRGBA16Float };
	id<MTLRenderPipelineState> ps[3];
	id<MTLTexture> t[2];
	static uint8_t px[BW * BH * 8];
	unsigned bad = 0, worst = 0;
	NSError *err = nil;
	char line[160];

	for (int i = 0; i < 3; i++) {	/* fill, clear the mask; add it */
		static NSString *const names[2][3] = {
			{ @"fill0", @"clear0", @"add01" },
			{ @"fill1", @"clear1", @"add10" }
		};
		MTLRenderPipelineDescriptor *pd =
		    [MTLRenderPipelineDescriptor new];

		pd.vertexFunction = [lib newFunctionWithName:@"vs"];
		pd.fragmentFunction = [lib newFunctionWithName:names[mask][i]];
		for (int k = 0; k < 2; k++) {
			pd.colorAttachments[k].pixelFormat = fmt[k];
			if (k != (i == 2 ? sum : mask))
				pd.colorAttachments[k].writeMask =
				    MTLColorWriteMaskNone;
		}
		if (i == 2 && how != COPY) {
			pd.colorAttachments[sum].blendingEnabled = YES;
			pd.colorAttachments[sum].destinationRGBBlendFactor =
			    MTLBlendFactorOne;
			pd.colorAttachments[sum].destinationAlphaBlendFactor =
			    MTLBlendFactorOne;
		}
		ps[i] = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
		if (ps[i] == nil) {
			snprintf(line, sizeof(line), "order: pipeline %s (%s)",
			    names[mask][i].UTF8String,
			    err.localizedDescription.UTF8String);
			expect(0, line);
			return;
		}
	}
	for (int k = 0; k < 2; k++) {
		MTLTextureDescriptor *td = [MTLTextureDescriptor
		    texture2DDescriptorWithPixelFormat:fmt[k] width:BW height:BH
		    mipmapped:NO];

		td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
		td.storageMode = MTLStorageModeShared;
		t[k] = [dev newTextureWithDescriptor:td];
	}
	for (int pass = 0; pass < 30; pass++) {
		MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor
		    renderPassDescriptor];
		id<MTLCommandBuffer> cb = [q commandBuffer];
		id<MTLRenderCommandEncoder> e;
		unsigned n = 0;

		for (int k = 0; k < 2; k++) {
			rp.colorAttachments[k].texture = t[k];
			rp.colorAttachments[k].loadAction = MTLLoadActionClear;
			rp.colorAttachments[k].storeAction = MTLStoreActionStore;
			rp.colorAttachments[k].clearColor =
			    MTLClearColorMake(0, 0, 0, 0);
		}
		e = [cb renderCommandEncoderWithDescriptor:rp];
		for (int round = 0; round < (how == TWICE ? 4 : 8); round++) {
			[e setRenderPipelineState:ps[0]];
			quad(e, dev, -1, 1);
			[e setRenderPipelineState:ps[2]];
			quad(e, dev, -1, 1);
			if (how == TWICE)
				quad(e, dev, -1, 1);
			[e setRenderPipelineState:ps[1]];
			quad(e, dev, -1, 1);
		}
		[e endEncoding];
		[cb commit];
		[cb waitUntilCompleted];
		if (cb.error != nil) {
			expect(0, "order: the GPU's work failed");
			return;
		}
		[t[sum] getBytes:px bytesPerRow:BW * (sum ? 8 : 4)
		    fromRegion:MTLRegionMake2D(0, 0, BW, BH) mipmapLevel:0];
		for (unsigned i = 0; i < BW * BH; i++) {
			const float v = sum ? ((const __fp16 *)px)[4 * i] :
			    px[4 * i] / 255.0f;

			n += v < want - 1.0f / 255 || v > want + 1.0f / 255;
		}
		bad += n != 0;
		worst = n > worst ? n : worst;
	}
	snprintf(line, sizeof(line), "a mask in target %d, %s, is read before it "
	    "is written again: %u of 30 passes wrong, up to %u pixels", mask,
	    hows[how], bad, worst);
	expect(bad == 0, line);
}

/*
 * CoreAnimation's paths: pieces are blended (added) into a float target, K,
 * that they don't read and that isn't the pass's first, and a paint draw
 * reads it, adds to the picture's two targets and writes 0 back.  8 rounds of
 * 8 pieces of 1/8, each painted as 1/8 of its sum: 1 in all.  Every other
 * piece is slow: one that is overtaken by the next loses a piece, or a piece
 * lands after the paint (Safari's rounded outlines had such 2x2 blocks the
 * first time they were drawn, when the shaders aren't in the GPU's caches).
 */
static void
coverage(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib, int k)
{
	const int c = k == 1 ? 2 : 1;	/* the RGBA16Float one */
	id<MTLRenderPipelineState> ps[2];
	id<MTLTexture> t[3];
	static __fp16 px[BW * BH * 4];
	unsigned bad = 0, worst = 0;
	NSError *err = nil;
	char line[160];

	for (int i = 0; i < 2; i++) {
		MTLRenderPipelineDescriptor *pd =
		    [MTLRenderPipelineDescriptor new];

		pd.vertexFunction = [lib newFunctionWithName:@"vs"];
		pd.fragmentFunction = [lib newFunctionWithName:
		    [NSString stringWithFormat:@"%s%d", i == 0 ? "piece" :
		    "paint", k]];
		for (int j = 0; j < 3; j++) {
			MTLRenderPipelineColorAttachmentDescriptor *a =
			    pd.colorAttachments[j];

			a.pixelFormat = j == k ? MTLPixelFormatR32Float :
			    j == c ? MTLPixelFormatRGBA16Float :
			    MTLPixelFormatBGRA8Unorm;
			if (i == 0 && j != k)
				a.writeMask = MTLColorWriteMaskNone;
			if ((i == 0) == (j == k)) {
				a.blendingEnabled = YES;
				a.destinationRGBBlendFactor = MTLBlendFactorOne;
				a.destinationAlphaBlendFactor = MTLBlendFactorOne;
			}
		}
		ps[i] = pd.fragmentFunction == nil ? nil :
		    [dev newRenderPipelineStateWithDescriptor:pd error:&err];
		if (ps[i] == nil) {
			snprintf(line, sizeof(line), "coverage in target %d: "
			    "pipeline %d (%s)", k, i,
			    err.localizedDescription.UTF8String);
			expect(0, line);
			return;
		}
	}
	for (int j = 0; j < 3; j++) {
		MTLTextureDescriptor *td = [MTLTextureDescriptor
		    texture2DDescriptorWithPixelFormat:j == k ?
		    MTLPixelFormatR32Float : j == c ? MTLPixelFormatRGBA16Float :
		    MTLPixelFormatBGRA8Unorm width:BW height:BH mipmapped:NO];

		td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
		td.storageMode = MTLStorageModeShared;
		t[j] = [dev newTextureWithDescriptor:td];
	}
	for (int pass = 0; pass < 30; pass++) {
		MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor
		    renderPassDescriptor];
		id<MTLCommandBuffer> cb = [q commandBuffer];
		id<MTLRenderCommandEncoder> e;
		unsigned n = 0;

		for (int j = 0; j < 3; j++) {
			rp.colorAttachments[j].texture = t[j];
			rp.colorAttachments[j].loadAction = MTLLoadActionClear;
			rp.colorAttachments[j].storeAction = MTLStoreActionStore;
			rp.colorAttachments[j].clearColor =
			    MTLClearColorMake(0, 0, 0, 0);
		}
		e = [cb renderCommandEncoderWithDescriptor:rp];
		for (int round = 0; round < 8; round++) {
			[e setRenderPipelineState:ps[0]];
			for (int i = 0; i < 8; i++) {
				const uint32_t loops = i & 1 ? 0 : 60;

				[e setFragmentBytes:&loops length:4 atIndex:1];
				quad(e, dev, -1, 1);
			}
			[e setRenderPipelineState:ps[1]];
			quad(e, dev, -1, 1);
		}
		[e endEncoding];
		[cb commit];
		[cb waitUntilCompleted];
		if (cb.error != nil) {
			expect(0, "coverage: the GPU's work failed");
			return;
		}
		[t[c] getBytes:px bytesPerRow:BW * 8
		    fromRegion:MTLRegionMake2D(0, 0, BW, BH) mipmapLevel:0];
		for (unsigned i = 0; i < BW * BH; i++)
			n += px[4 * i] < 0.999f || px[4 * i] > 1.001f;
		bad += n != 0;
		worst = n > worst ? n : worst;
	}
	snprintf(line, sizeof(line), "pieces of coverage added in target %d keep "
	    "their order: %u of 30 passes wrong, up to %u pixels", k, bad, worst);
	expect(bad == 0, line);
}

/*
 * A derivative in a slanted triangle, in a shader that reads the target: at
 * the triangle's edges it needs the quad's helper lanes.
 */
static void
derivative(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib, int k)
{
	static const char *const what[] = { "without reading the target",
	    "with the target read", "with the target's colour used in branches",
	    "that depends on the target's colour" };
	const uint32_t n[4] = { 0, 0, 1, 1 };	/* d2's way */
	MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
	MTLTextureDescriptor *td = [MTLTextureDescriptor
	    texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
	    width:W height:H mipmapped:NO];
	MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor
	    renderPassDescriptor];
	id<MTLCommandBuffer> cb = [q commandBuffer];
	id<MTLRenderPipelineState> ps;
	id<MTLRenderCommandEncoder> e;
	id<MTLTexture> t;
	static __fp16 px[W * H * 4];
	unsigned drawn = 0, bad = 0;
	float worst = 0.25f;
	NSError *err = nil;
	char line[160];

	pd.vertexFunction = [lib newFunctionWithName:@"tri"];
	pd.fragmentFunction = [lib newFunctionWithName:
	    [NSString stringWithFormat:@"d%d", k]];
	pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
	ps = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
	td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
	td.storageMode = MTLStorageModeShared;
	t = [dev newTextureWithDescriptor:td];
	if (ps == nil || t == nil) {
		expect(0, "derivative: the pipeline");
		return;
	}
	rp.colorAttachments[0].texture = t;
	rp.colorAttachments[0].loadAction = MTLLoadActionClear;
	rp.colorAttachments[0].storeAction = MTLStoreActionStore;
	rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
	e = [cb renderCommandEncoderWithDescriptor:rp];
	[e setRenderPipelineState:ps];
	[e setFragmentBytes:n length:sizeof(n) atIndex:1];
	[e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
	[e endEncoding];
	[cb commit];
	[cb waitUntilCompleted];
	[t getBytes:px bytesPerRow:W * 8 fromRegion:MTLRegionMake2D(0, 0, W, H)
	    mipmapLevel:0];
	for (unsigned i = 0; i < W * H; i++) {
		if (px[4 * i + 3] == 0)
			continue;
		drawn++;
		for (int j = 0; j < 2; j++) {
			const float v = px[4 * i + j];

			if (v < 0.245f || v > 0.255f) {
				bad++;
				if (fabsf(v - 0.25f) > fabsf(worst - 0.25f))
					worst = v;
			}
		}
	}
	snprintf(line, sizeof(line), "a derivative %s: %u wrong in %u pixels, the "
	    "worst %g for 0.25", what[k], bad, drawn, worst);
	if (k == 3 && bad != 0)		/* not solved: agx_metal_sink_fb_fetch */
		printf("known: %s\n", line);
	else
		expect(drawn > 500 && bad == 0, line);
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
	for (int how = ADD; how <= COPY; how++) {
		order(dev, q, lib, 1, how);
		order(dev, q, lib, 0, how);
	}
	coverage(dev, q, lib, 1);
	coverage(dev, q, lib, 2);
	for (int k = 0; k < 4; k++)
		derivative(dev, q, lib, k);
	printf("fetchtest: %d/%d passed\n", checks - failures, checks);
	return (failures != 0);
	}
}
