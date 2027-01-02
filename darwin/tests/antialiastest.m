/*
 * antialiastest: an antialiased WebGL canvas as ANGLE draws it: a 4-sample
 * render target whose usage has ShaderWrite, a fragment shader that calls
 * get_num_samples(), resolved into a texture of one sample.  The target was
 * refused and the pipeline not made, so GitHub's globe was never drawn.
 *
 * A triangle over the lower left half of the target has its samples per
 * pixel / 8 in red: read back at 1 and at 4 samples, with the diagonal's
 * pixels between the two colours at 4 only.  Green comes from a vertex buffer with the
 * constant step function, ANGLE's attributes that are switched off; a second draw as
 * deep as the first, without green, has to fail the depth test of the
 * Depth32Float_Stencil8 texture, which the host had ignored.  The shaders
 * write a sample mask of all ones, as ANGLE's do: it must not replace the
 * triangle's own coverage, or there are no mixed pixels.  The samples are
 * then read by shaders too.
 *
 * Build: sh foundtest.sh antialiastest Metal.  Run in macOS: ./antialiastest
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <stdlib.h>

#define	SIZE	64

#undef check		/* AssertMacros.h */

static int failures;

static void
check(bool ok, const char *what, NSUInteger samples, int got)
{

	printf("%s: %s, %lu samples (%d)\n", ok ? "ok" : "FAIL", what,
	    (unsigned long)samples, got);
	if (!ok)
		failures++;
}

static NSString *const source =
    @"#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct in { float green [[attribute(0)]]; };\n"
    "struct out { float4 p [[position]]; float green; };\n"
    "vertex out v(in a [[stage_in]], uint i [[vertex_id]]) {\n"
    "	const float2 p[3] = { {-1, -1}, {1, -1}, {-1, 1} };\n"
    "	return { float4(p[i], 0, 1), a.green };\n"
    "}\n"
    "struct masked { float4 c [[color(0)]]; uint m [[sample_mask]]; };\n"
    "fragment masked f(out o [[stage_in]]) {\n"
    "	return { float4(float(get_num_samples()) / 8, o.green, 0, 1),\n"
    "	    0xffffffff };\n"
    "}\n"
    /* the same mask, but not known when it is compiled */
    "fragment masked f_later(out o [[stage_in]]) {\n"
    "	return { float4(float(get_num_samples()) / 8, o.green, 0, 1),\n"
    "	    o.green > 0.5 ? 0xffffffff : 1 };\n"
    "}\n"
    "vertex float4 all_v(uint i [[vertex_id]]) {\n"
    "	return float4(i == 1 ? 3 : -1, i == 2 ? 3 : -1, 0, 1);\n"
    "}\n"
    /* the mean of the samples, as ANGLE's blitFloatFS */
    "fragment float4 mean_f(float4 p [[position]],\n"
    "    texture2d_ms<float> t [[texture(0)]]) {\n"
    "	float4 c = 0;\n"
    "	for (uint i = 0; i < t.get_num_samples(); i++)\n"
    "		c += t.read(uint2(p.xy), i);\n"
    "	return c / t.get_num_samples();\n"
    "}\n"
    /* each sample alone, to a buffer */
    "kernel void each_k(texture2d_ms<float> t [[texture(0)]],\n"
    "    device float *o [[buffer(0)]], uint2 p [[thread_position_in_grid]]) {\n"
    "	for (uint i = 0; i < 4; i++)\n"
    "		o[(p.y * t.get_width() + p.x) * 4 + i] = t.read(p, i).b;\n"
    "}\n";

/*
 * The 4-sample target's samples read by shaders: one by one they are red or
 * blue, and their mean is what the GPU's resolve made (want).
 */
static void
read_samples(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib,
    id<MTLTexture> target, const uint8_t *want)
{
	MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
	MTLRenderPassDescriptor *rp =
	    [MTLRenderPassDescriptor renderPassDescriptor];
	MTLTextureDescriptor *td = [MTLTextureDescriptor
	    texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
	    width:SIZE height:SIZE mipmapped:NO];
	id<MTLBuffer> out = [dev newBufferWithLength:SIZE * SIZE * 4
	    options:MTLResourceStorageModeShared];
	id<MTLBuffer> each = [dev newBufferWithLength:SIZE * SIZE * 16
	    options:MTLResourceStorageModeShared];
	id<MTLComputePipelineState> cps;
	id<MTLRenderPipelineState> ps;
	id<MTLRenderCommandEncoder> re;
	id<MTLComputeCommandEncoder> ce;
	id<MTLBlitCommandEncoder> be;
	id<MTLCommandBuffer> cb;
	id<MTLTexture> mean;
	const uint8_t *p;
	const float *s;
	int i, wrong = 0, mixed = 0;

	td.storageMode = MTLStorageModePrivate;
	td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
	mean = [dev newTextureWithDescriptor:td];
	pd.vertexFunction = [lib newFunctionWithName:@"all_v"];
	pd.fragmentFunction = [lib newFunctionWithName:@"mean_f"];
	pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
	ps = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
	cps = [dev newComputePipelineStateWithFunction:
	    [lib newFunctionWithName:@"each_k"] error:nil];
	if (ps == nil || cps == nil) {
		check(false, "the pipelines that read samples", 4, 0);
		return;
	}
	rp.colorAttachments[0].texture = mean;
	rp.colorAttachments[0].loadAction = MTLLoadActionClear;
	rp.colorAttachments[0].storeAction = MTLStoreActionStore;
	cb = [q commandBuffer];
	re = [cb renderCommandEncoderWithDescriptor:rp];
	[re setRenderPipelineState:ps];
	[re setFragmentTexture:target atIndex:0];
	[re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0
	    vertexCount:3];
	[re endEncoding];
	ce = [cb computeCommandEncoder];
	[ce setComputePipelineState:cps];
	[ce setTexture:target atIndex:0];
	[ce setBuffer:each offset:0 atIndex:0];
	[ce dispatchThreadgroups:MTLSizeMake(SIZE / 8, SIZE / 8, 1)
	    threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
	[ce endEncoding];
	be = [cb blitCommandEncoder];
	[be copyFromTexture:mean sourceSlice:0 sourceLevel:0
	    sourceOrigin:MTLOriginMake(0, 0, 0)
	    sourceSize:MTLSizeMake(SIZE, SIZE, 1) toBuffer:out
	    destinationOffset:0 destinationBytesPerRow:SIZE * 4
	    destinationBytesPerImage:SIZE * SIZE * 4];
	[be endEncoding];
	[cb commit];
	[cb waitUntilCompleted];

	s = each.contents;
	for (i = 0; i < SIZE * SIZE; i++, s += 4)
		if (s[0] != s[1] || s[0] != s[2] || s[0] != s[3])
			mixed++;
	check(mixed >= SIZE / 2, "pixels whose samples differ", 4, mixed);
	p = out.contents;
	for (i = 0; i < SIZE * SIZE * 4; i++)
		if (abs(p[i] - want[i]) > 1)
			wrong++;
	check(wrong == 0, "the mean in a shader is the GPU's: values wrong", 4,
	    wrong);
}

static void
draw(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib,
    NSUInteger samples, NSString *fragment)
{
	MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
	MTLRenderPassDescriptor *rp =
	    [MTLRenderPassDescriptor renderPassDescriptor];
	MTLTextureDescriptor *td = [MTLTextureDescriptor
	    texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
	    width:SIZE height:SIZE mipmapped:NO];
	MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new];
	id<MTLDepthStencilState> ds;
	id<MTLTexture> target, resolved, depth;
	id<MTLRenderPipelineState> ps;
	id<MTLRenderCommandEncoder> re;
	id<MTLBlitCommandEncoder> be;
	id<MTLCommandBuffer> cb;
	id<MTLBuffer> out;
	MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
	/* all three vertices get the first */
	const float greens[3] = { 1, 0, 0 };
	NSError *error = nil;
	const uint8_t *p;
	int x, mixed = 0;

	pd.vertexFunction = [lib newFunctionWithName:@"v"];
	pd.fragmentFunction = [lib newFunctionWithName:fragment];
	pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
	pd.rasterSampleCount = samples;
	pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
	pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
	vd.attributes[0].format = MTLVertexFormatFloat;
	vd.attributes[0].bufferIndex = 0;
	vd.layouts[0].stride = 4;
	vd.layouts[0].stepFunction = MTLVertexStepFunctionConstant;
	vd.layouts[0].stepRate = 0;
	pd.vertexDescriptor = vd;
	ps = [dev newRenderPipelineStateWithDescriptor:pd error:&error];
	if (ps == nil) {
		printf("%s\n", error.description.UTF8String);
		check(false, "the pipeline", samples, 0);
		return;
	}

	td.storageMode = MTLStorageModePrivate;
	td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead |
	    MTLTextureUsageShaderWrite;
	resolved = [dev newTextureWithDescriptor:td];
	target = resolved;
	if (samples > 1) {
		td.textureType = MTLTextureType2DMultisample;
		td.sampleCount = samples;
		target = [dev newTextureWithDescriptor:td];
	}
	td.pixelFormat = MTLPixelFormatDepth32Float_Stencil8;
	td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
	depth = [dev newTextureWithDescriptor:td];
	dd.depthCompareFunction = MTLCompareFunctionLess;
	dd.depthWriteEnabled = YES;
	ds = [dev newDepthStencilStateWithDescriptor:dd];
	out = [dev newBufferWithLength:SIZE * SIZE * 4
	    options:MTLResourceStorageModeShared];
	if (target == nil || out == nil || depth == nil || ds == nil) {
		check(false, "the target", samples, 0);
		return;
	}

	rp.colorAttachments[0].texture = target;
	rp.colorAttachments[0].loadAction = MTLLoadActionClear;
	rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 1, 1);
	rp.colorAttachments[0].storeAction = MTLStoreActionStore;
	rp.depthAttachment.texture = depth;
	rp.depthAttachment.loadAction = MTLLoadActionClear;
	rp.depthAttachment.clearDepth = 1;
	rp.stencilAttachment.texture = depth;
	rp.stencilAttachment.loadAction = MTLLoadActionClear;
	if (samples > 1) {
		rp.colorAttachments[0].resolveTexture = resolved;
		rp.colorAttachments[0].storeAction =
		    MTLStoreActionStoreAndMultisampleResolve;
	}
	cb = [q commandBuffer];
	re = [cb renderCommandEncoderWithDescriptor:rp];
	[re setRenderPipelineState:ps];
	[re setDepthStencilState:ds];
	[re setVertexBytes:greens length:sizeof(greens) atIndex:0];
	[re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0
	    vertexCount:3];
	/* not green, and as deep: the depth test leaves it out */
	[re setVertexBytes:&greens[1] length:4 atIndex:0];
	[re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0
	    vertexCount:3];
	[re endEncoding];
	be = [cb blitCommandEncoder];
	[be copyFromTexture:resolved sourceSlice:0 sourceLevel:0
	    sourceOrigin:MTLOriginMake(0, 0, 0)
	    sourceSize:MTLSizeMake(SIZE, SIZE, 1) toBuffer:out
	    destinationOffset:0 destinationBytesPerRow:SIZE * 4
	    destinationBytesPerImage:SIZE * SIZE * 4];
	[be endEncoding];
	[cb commit];
	[cb waitUntilCompleted];
	check(cb.status == MTLCommandBufferStatusCompleted, "the work's end",
	    samples, (int)cb.status);

	p = out.contents;
	/* row 48, column 8 is in the triangle; row 8, column 56 outside */
	x = p[(48 * SIZE + 8) * 4];
	check(abs(x - (int)(samples * 255 / 8)) <= 1 &&
	    p[(48 * SIZE + 8) * 4 + 2] == 0, "red inside", samples, x);
	x = p[(48 * SIZE + 8) * 4 + 1];
	check(x == 255, "the constant vertex value", samples, x);
	x = p[(8 * SIZE + 56) * 4 + 2];
	check(x == 255 && p[(8 * SIZE + 56) * 4] == 0, "blue outside",
	    samples, x);
	for (x = 0; x < SIZE * SIZE; x++)
		if (p[x * 4 + 2] != 0 && p[x * 4 + 2] != 255)
			mixed++;
	check(samples > 1 ? mixed >= SIZE / 2 : mixed == 0, "mixed pixels",
	    samples, mixed);
	if (samples > 1)
		read_samples(dev, q, lib, target, p);
}

int
main(void)
{
	@autoreleasepool {
		id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
		id<MTLCommandQueue> q = [dev newCommandQueue];
		NSError *error = nil;
		id<MTLLibrary> lib = [dev newLibraryWithSource:source
		    options:nil error:&error];

		if (lib == nil) {
			printf("FAIL: the library: %s\n",
			    error.description.UTF8String);
			return (1);
		}
		draw(dev, q, lib, 1, @"f");
		draw(dev, q, lib, 4, @"f");
		draw(dev, q, lib, 1, @"f_later");
		draw(dev, q, lib, 4, @"f_later");
	}
	printf("%s\n", failures == 0 ? "PASS" : "FAIL");
	return (failures != 0);
}
