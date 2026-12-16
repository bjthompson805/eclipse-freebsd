/*
 * ordertest: draws in one render pass are painted in order, on Indium.
 * CoreAnimation fills the screen with one opaque quad and draws a layer
 * over it in the same pass, both at the same depth, in a pass with no
 * depth attachment; the later draw must win (WindowServer's frame showed
 * the fill instead of the Language Chooser's layer).
 *
 * A pass with one color attachment and no depth: a full-target red quad,
 * then a green one over it, then a blue one over the left half.  Then the
 * same with a second color attachment the pipelines don't write (write
 * mask 0), as CoreAnimation's passes have.
 *
 * Build: sh ordertest.sh.  Run: ./ordertest
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>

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
    "struct V { float4 p [[position]]; half4 c; };\n"
    "vertex V vs(uint vid [[vertex_id]], constant float4 *q [[buffer(0)]]) {\n"
    "  V v; float2 a = float2(vid & 1, vid >> 1);\n"
    "  v.p = float4(mix(q[0].xy, q[0].zw, a), 0.0, 1.0);\n"
    "  v.c = half4(q[1]); return v;\n"
    "}\n"
    "fragment half4 fs(V v [[stage_in]]) { return v.c; }\n";

static void
quad(id<MTLRenderCommandEncoder> e, id<MTLDevice> dev, float x0, float x1,
    float r, float g, float b)
{
	float q[8] = { x0, -1, x1, 1, r, g, b, 1 };
	id<MTLBuffer> buf = [dev newBufferWithBytes:q length:sizeof(q)
	    options:MTLResourceStorageModeShared];

	[e setVertexBuffer:buf offset:0 atIndex:0];
	[e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0
	    vertexCount:4];
}

static void
run(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib, bool two,
    const char *what)
{
	MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
	MTLTextureDescriptor *td = [MTLTextureDescriptor
	    texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
	    width:W height:H mipmapped:NO];
	MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor
	    renderPassDescriptor];
	id<MTLRenderPipelineState> ps;
	id<MTLTexture> t, t1 = nil;
	id<MTLCommandBuffer> cb;
	id<MTLRenderCommandEncoder> e;
	NSError *err = nil;
	static uint32_t px[W * H];
	unsigned x, y, left = 0, right = 0;
	char line[256];

	td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
	td.storageMode = MTLStorageModeShared;
	t = [dev newTextureWithDescriptor:td];
	pd.vertexFunction = [lib newFunctionWithName:@"vs"];
	pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
	pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
	rp.colorAttachments[0].texture = t;
	rp.colorAttachments[0].loadAction = MTLLoadActionClear;
	rp.colorAttachments[0].storeAction = MTLStoreActionStore;
	rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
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
	quad(e, dev, -1, 1, 1, 0, 0);		/* red, all of it */
	quad(e, dev, -1, 1, 0, 1, 0);		/* green over it */
	quad(e, dev, -1, 0, 0, 0, 1);		/* blue over the left half */
	[e endEncoding];
	[cb commit];
	[cb waitUntilCompleted];
	[t getBytes:px bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H)
	    mipmapLevel:0];
	for (y = 0; y < H; y++)
		for (x = 0; x < W; x++) {
			if (x < W / 2)
				left += px[y * W + x] == 0xff0000ff;
			else
				right += px[y * W + x] == 0xff00ff00;
		}
	snprintf(line, sizeof(line), "%s: the last draw over each pixel is "
	    "what it shows (left blue %u/%u, right green %u/%u; a pixel "
	    "%#x %#x)", what, left, W * H / 2, right, W * H / 2, px[W * 8 + 4],
	    px[W * 8 + W - 4]);
	expect(cb.error == nil && left == W * H / 2 && right == W * H / 2, line);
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
	run(dev, q, lib, false, "one color attachment, no depth");
	run(dev, q, lib, true, "two color attachments, the second unwritten");
	printf("ordertest: %d/%d passed\n", checks - failures, checks);
	return (failures != 0);
	}
}
