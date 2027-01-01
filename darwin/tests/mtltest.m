/*
 * mtltest: the Metal API in a Darwin process, on the M5 through Darling's
 * Metal.framework and the native AGX Indium (mesa-aurora indium_agx): a
 * device, a library from a .metallib, compute pipelines, buffers, a command
 * queue, buffer and compute encoder, textures and samplers, render
 * pipelines and passes (tritest.metallib, see render()), indirect
 * dispatches and draws (indirect()), indirect command buffers encoded by a
 * kernel (icb()), and the results checked.
 *
 * The kernels are darwin/metal/test/runtest.metal, compiled by Apple's
 * compiler to runtest.metallib in $METAL_RUN_DIR (default obj/metal-run in
 * the repository, see metal_run_dir()):
 *   mul_add  out[i] = in[i] * 3 + 7               (buffers 0 and 1)
 *   cmul     out[i] = in[i] * k.mul + k.add        (k from setBytes, {5, 11})
 *
 * Build: sh mtltest.sh. Run: ./mtltest [runtest.metallib [tritest.metallib]]
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

/* Where the compiled .metallib files are: $METAL_RUN_DIR, else obj/metal-run
 * of the repository this test was built in (darwin/tests/../../obj). */
static NSString *
metal_run_dir(void)
{
	const char *e = getenv("METAL_RUN_DIR");
	NSString *dir = [[NSProcessInfo processInfo].arguments[0]
	    stringByDeletingLastPathComponent];
	char path[PATH_MAX], real[PATH_MAX];

	if (e != NULL)
		return @(e);
	/* realpath, not stringByStandardizingPath: that drops the ".." of
	 * "./../../obj" (a test run as ./mtltest) */
	snprintf(path, sizeof(path), "%s/../../obj/metal-run",
	    dir.length > 0 ? dir.fileSystemRepresentation : ".");
	return @(realpath(path, real) != NULL ? real : path);
}

#define N 256

static int passed, failed;

static void
expect(BOOL ok, NSString *what)
{
	printf("%s: %s\n", ok ? "ok" : "FAIL", what.UTF8String);
	if (ok)
		passed++;
	else
		failed++;
}

/* run KERNEL over N threads in groups of 64 with in/out buffers (and K as
 * bytes at index 2 when given); out[i] must be i * mul + add */
static void
run(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *kernel,
    const uint32_t *k, uint32_t mul, uint32_t add)
{
	NSError *err = nil;
	id<MTLFunction> fn = [lib newFunctionWithName: kernel];
	expect(fn != nil, [NSString stringWithFormat: @"%@: newFunctionWithName", kernel]);
	if (!fn)
		return;
	id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction: fn error: &err];
	expect(pso != nil, [NSString stringWithFormat: @"%@: compute pipeline (%@)", kernel,
	    err ? err.localizedDescription : @"no error"]);
	if (!pso)
		return;

	uint32_t in[N];
	for (unsigned i = 0; i < N; i++)
		in[i] = i;
	id<MTLBuffer> inb = [dev newBufferWithBytes: in length: sizeof(in)
	    options: MTLResourceStorageModeShared];
	id<MTLBuffer> outb = [dev newBufferWithLength: sizeof(in)
	    options: MTLResourceStorageModeShared];
	memset(outb.contents, 0xa5, sizeof(in));

	id<MTLCommandQueue> queue = [dev newCommandQueue];
	id<MTLCommandBuffer> cb = [queue commandBuffer];
	id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
	[enc setComputePipelineState: pso];
	[enc setBuffer: inb offset: 0 atIndex: 0];
	[enc setBuffer: outb offset: 0 atIndex: 1];
	if (k)
		[enc setBytes: k length: 2 * sizeof(uint32_t) atIndex: 2];
	[enc dispatchThreads: MTLSizeMake(N, 1, 1) threadsPerThreadgroup: MTLSizeMake(64, 1, 1)];
	[enc endEncoding];
	[cb commit];
	[cb waitUntilCompleted];
	expect(cb.status == MTLCommandBufferStatusCompleted,
	    [NSString stringWithFormat: @"%@: command buffer completed (status %ld, error %@)",
	    kernel, (long)cb.status, cb.error]);

	const uint32_t *out = outb.contents;
	unsigned bad = 0;
	for (unsigned i = 0; i < N; i++) {
		if (out[i] != i * mul + add && bad++ < 4)
			printf("  out[%u] = %#x, expected %#x\n", i, out[i], i * mul + add);
	}
	expect(bad == 0, [NSString stringWithFormat: @"%@: %u of %u results right", kernel, N - bad, N]);
}

/* one dispatch of KERNEL over N threads in groups of 64 with ENCODE's
 * bindings; whether the command buffer completed */
static BOOL
dispatch(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *kernel,
    void (^encode)(id<MTLComputeCommandEncoder>))
{
	NSError *err = nil;
	id<MTLFunction> fn = [lib newFunctionWithName: kernel];
	id<MTLComputePipelineState> pso = fn ?
	    [dev newComputePipelineStateWithFunction: fn error: &err] : nil;
	expect(pso != nil, [NSString stringWithFormat: @"%@: compute pipeline (%@)", kernel,
	    err ? err.localizedDescription : @"no error"]);
	if (!pso)
		return NO;
	id<MTLCommandQueue> queue = [dev newCommandQueue];
	id<MTLCommandBuffer> cb = [queue commandBuffer];
	id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
	[enc setComputePipelineState: pso];
	encode(enc);
	[enc dispatchThreads: MTLSizeMake(N, 1, 1) threadsPerThreadgroup: MTLSizeMake(64, 1, 1)];
	[enc endEncoding];
	[cb commit];
	[cb waitUntilCompleted];
	return cb.status == MTLCommandBufferStatusCompleted;
}

/* textures through Metal: tex_sample samples a 64 x N/64 R32Float texture
 * (texture 1, i*4+3, uploaded with replaceRegion) with a nearest, clamped
 * sampler (sampler 0); tex_write writes id*5+1 to an R32Uint texture
 * (texture 2), read back with getBytes */
static void
textures(id<MTLDevice> dev, id<MTLLibrary> lib)
{
	MTLTextureDescriptor *td = [MTLTextureDescriptor
	    texture2DDescriptorWithPixelFormat: MTLPixelFormatR32Float
	    width: 64 height: N / 64 mipmapped: NO];
	td.usage = MTLTextureUsageShaderRead;
	td.storageMode = MTLStorageModeShared;
	id<MTLTexture> tf = [dev newTextureWithDescriptor: td];
	expect(tf != nil, @"newTextureWithDescriptor R32Float");
	float texels[N];
	for (unsigned i = 0; i < N; i++)
		texels[i] = i * 4 + 3;
	[tf replaceRegion: MTLRegionMake2D(0, 0, 64, N / 64) mipmapLevel: 0
	    withBytes: texels bytesPerRow: 64 * sizeof(float)];

	MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
	sd.minFilter = MTLSamplerMinMagFilterNearest;
	sd.magFilter = MTLSamplerMinMagFilterNearest;
	sd.sAddressMode = MTLSamplerAddressModeClampToEdge;
	sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
	id<MTLSamplerState> ss = [dev newSamplerStateWithDescriptor: sd];
	expect(ss != nil, @"newSamplerStateWithDescriptor nearest/clamp");

	id<MTLBuffer> outb = [dev newBufferWithLength: N * 4 options: MTLResourceStorageModeShared];
	memset(outb.contents, 0xa5, N * 4);
	BOOL done = tf && ss && dispatch(dev, lib, @"tex_sample", ^(id<MTLComputeCommandEncoder> e) {
		[e setTexture: tf atIndex: 1];
		[e setSamplerState: ss atIndex: 0];
		[e setBuffer: outb offset: 0 atIndex: 1];
	});
	const uint32_t *out = outb.contents;
	unsigned bad = 0;
	for (unsigned i = 0; done && i < N; i++)
		bad += out[i] != i * 4 + 3;
	expect(done && bad == 0, [NSString stringWithFormat: @"tex_sample: %u of %u right",
	    done ? N - bad : 0, N]);

	td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat: MTLPixelFormatR32Uint
	    width: 64 height: N / 64 mipmapped: NO];
	td.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
	td.storageMode = MTLStorageModeShared;
	id<MTLTexture> tw = [dev newTextureWithDescriptor: td];
	expect(tw != nil, @"newTextureWithDescriptor R32Uint, shader write");
	done = tw && dispatch(dev, lib, @"tex_write", ^(id<MTLComputeCommandEncoder> e) {
		[e setTexture: tw atIndex: 2];
	});
	uint32_t written[N];
	memset(written, 0, sizeof(written));
	if (done)
		[tw getBytes: written bytesPerRow: 64 * 4
		    fromRegion: MTLRegionMake2D(0, 0, 64, N / 64) mipmapLevel: 0];
	bad = 0;
	for (unsigned i = 0; done && i < N; i++)
		bad += written[i] != i * 5 + 1;
	expect(done && bad == 0, [NSString stringWithFormat: @"tex_write: %u of %u right",
	    done ? N - bad : 0, N]);
}

#define S 64

static uint32_t
rgba(unsigned r, unsigned g, unsigned b, unsigned a)
{
	return r | g << 8 | b << 16 | (uint32_t)a << 24;
}

static id<MTLTexture>
target(id<MTLDevice> dev, MTLPixelFormat format)
{
	MTLTextureDescriptor *td = [MTLTextureDescriptor
	    texture2DDescriptorWithPixelFormat: format width: S height: S mipmapped: NO];
	td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
	td.storageMode = format == MTLPixelFormatDepth32Float ? MTLStorageModePrivate :
	    MTLStorageModeShared;
	return [dev newTextureWithDescriptor: td];
}

/* the texels of an S x S RGBA8 target against WANT, channels within TOL;
 * x == y (an edge through the pixel centres) left out when DIAG */
static unsigned
compare(id<MTLTexture> t, uint32_t (^want)(unsigned, unsigned), unsigned tol, BOOL diag)
{
	static uint32_t got[S * S];
	[t getBytes: got bytesPerRow: S * 4 fromRegion: MTLRegionMake2D(0, 0, S, S) mipmapLevel: 0];
	unsigned bad = 0;
	for (unsigned y = 0; y < S; y++) {
		for (unsigned x = 0; x < S; x++) {
			if (diag && x == y)
				continue;
			uint32_t g = got[y * S + x], w = want(x, y);
			BOOL off = NO;
			for (unsigned c = 0; c < 32; c += 8)
				off |= abs((int)((g >> c) & 0xff) - (int)((w >> c) & 0xff)) > (int)tol;
			if (off && bad++ < 4)
				printf("  (%u, %u) = %08x, expected %08x\n", x, y, g, w);
		}
	}
	return bad;
}

static id<MTLRenderPipelineState>
renderPipeline(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *vs, NSString *fs,
    MTLVertexDescriptor *vd, BOOL depth)
{
	MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
	d.vertexFunction = [lib newFunctionWithName: vs];
	d.fragmentFunction = [lib newFunctionWithName: fs];
	d.vertexDescriptor = vd;
	d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
	if (depth)
		d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
	NSError *err = nil;
	id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor: d error: &err];
	expect(pso != nil, [NSString stringWithFormat: @"%@/%@: render pipeline (%@)", vs, fs,
	    err ? err.localizedDescription : @"no error"]);
	return pso;
}

/*
 * Rendering into a mip level (CoreAnimation's variable blur draws its
 * chain so): a 64x64 RGBA8 target with 7 levels, level 0 cleared grey,
 * then tri_vs/tri_fs_colour into level 1 (32x32) over a clear to black
 * and into level 2 (16x16) over a clear to white.  Each level is read
 * back: level 0 still grey, the triangle in the lower-left half of 1 and
 * 2 (x < y), the clear colour in the rest.
 */
static void
renderLevels(id<MTLDevice> dev, id<MTLLibrary> lib)
{
	id<MTLCommandQueue> queue = [dev newCommandQueue];
	id<MTLRenderPipelineState> pso = renderPipeline(dev, lib, @"tri_vs", @"tri_fs_colour", nil, NO);
	MTLTextureDescriptor *td = [MTLTextureDescriptor
	    texture2DDescriptorWithPixelFormat: MTLPixelFormatRGBA8Unorm width: S height: S
	    mipmapped: YES];
	td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
	td.storageMode = MTLStorageModePrivate;
	id<MTLTexture> t = [dev newTextureWithDescriptor: td];
	static const double clears[3] = { 0.5, 0, 1 };
	static uint32_t got[S * S];
	unsigned level, bad[3] = { 0, 0, 0 };
	BOOL done = pso != nil && t != nil;

	expect(t != nil, @"mipmapped render target RGBA8Unorm");
	if (!done)
		return;
	id<MTLCommandBuffer> cb = [queue commandBuffer];
	for (level = 0; level < 3; level++) {
		MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
		rp.colorAttachments[0].texture = t;
		rp.colorAttachments[0].level = level;
		rp.colorAttachments[0].loadAction = MTLLoadActionClear;
		rp.colorAttachments[0].storeAction = MTLStoreActionStore;
		rp.colorAttachments[0].clearColor = MTLClearColorMake(clears[level],
		    clears[level], clears[level], 1);
		id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor: rp];
		if (level > 0) {
			[enc setRenderPipelineState: pso];
			[enc drawPrimitives: MTLPrimitiveTypeTriangle vertexStart: 0 vertexCount: 3];
		}
		[enc endEncoding];
	}
	/* private: read through a blit into a shared buffer, level by level */
	id<MTLBuffer> rb = [dev newBufferWithLength: 3 * S * S * 4 options: MTLResourceStorageModeShared];
	id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
	for (level = 0; level < 3; level++) {
		unsigned n = S >> level;
		[be copyFromTexture: t sourceSlice: 0 sourceLevel: level
		    sourceOrigin: MTLOriginMake(0, 0, 0) sourceSize: MTLSizeMake(n, n, 1)
		    toBuffer: rb destinationOffset: level * S * S * 4
		    destinationBytesPerRow: n * 4 destinationBytesPerImage: n * n * 4];
	}
	[be endEncoding];
	[cb commit];
	[cb waitUntilCompleted];
	done = cb.status == MTLCommandBufferStatusCompleted;
	for (level = 0; done && level < 3; level++) {
		unsigned n = S >> level, x, y;
		unsigned c = (unsigned)lrint(clears[level] * 255);

		memcpy(got, (const uint8_t *)rb.contents + level * S * S * 4, n * n * 4);
		for (y = 0; y < n; y++)
			for (x = 0; x < n; x++) {
				uint32_t want = rgba(c, c, c, 255), v = got[y * n + x];
				if (level > 0 && x < y) {
					double nx = (x + 0.5) / (n / 2) - 1,
					    ny = 1 - (y + 0.5) / (n / 2);
					double g = (nx + 1) / 2, b = (ny + 1) / 2, r = 1 - g - b;
					want = rgba(r * 255 + 0.5, g * 255 + 0.5, b * 255 + 0.5, 255);
				}
				/* the diagonal is either; channels within 2 */
				if (x == y && level > 0)
					continue;
				for (unsigned k = 0; k < 32; k += 8)
					if (abs((int)((v >> k) & 255) - (int)((want >> k) & 255)) > 2) {
						if (bad[level]++ < 3)
							printf("  level %u texel %u,%u = %08x, expected %08x\n",
							    level, x, y, v, want);
						break;
					}
			}
	}
	expect(done && bad[0] + bad[1] + bad[2] == 0, [NSString stringWithFormat:
	    @"render into levels 0, 1, 2: %u, %u, %u texels wrong (status %ld)", bad[0], bad[1],
	    bad[2], (long)cb.status]);
}

/* rendering through Metal, with tools/wow/darwin/metal/test/tritest.metal:
 * tri_vs + tri_fs_colour draws (-1,-1) red, (1,-1) green, (-1,1) blue over
 * a clear to (0,0,0,1): the texels x < y hold the interpolated colour.
 * Then tri_vs_depth from a vertex buffer (float3 + uchar4 normalized,
 * stride 16), indexed, with a Depth32Float attachment (Less, writes): a
 * quad at z 0.5 green, one at 0.8 red (hidden), the left half at 0.2 blue */
static void
render(id<MTLDevice> dev, id<MTLLibrary> lib)
{
	id<MTLCommandQueue> queue = [dev newCommandQueue];
	id<MTLRenderPipelineState> pso = renderPipeline(dev, lib, @"tri_vs", @"tri_fs_colour", nil, NO);
	id<MTLTexture> colour = target(dev, MTLPixelFormatRGBA8Unorm);
	expect(colour != nil, @"render target RGBA8Unorm");
	if (pso && colour) {
		MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
		rp.colorAttachments[0].texture = colour;
		rp.colorAttachments[0].loadAction = MTLLoadActionClear;
		rp.colorAttachments[0].storeAction = MTLStoreActionStore;
		rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor: rp];
		[enc setRenderPipelineState: pso];
		[enc drawPrimitives: MTLPrimitiveTypeTriangle vertexStart: 0 vertexCount: 3];
		[enc endEncoding];
		[cb commit];
		[cb waitUntilCompleted];
		BOOL done = cb.status == MTLCommandBufferStatusCompleted;
		unsigned bad = done ? compare(colour, ^uint32_t(unsigned x, unsigned y) {
			if (x >= y)
				return rgba(0, 0, 0, 255);
			double nx = (x + 0.5) / 32 - 1, ny = 1 - (y + 0.5) / 32;
			double g = (nx + 1) / 2, b = (ny + 1) / 2, r = 1 - g - b;
			return rgba(r * 255 + 0.5, g * 255 + 0.5, b * 255 + 0.5, 255);
		}, 2, YES) : S * S;
		expect(done && bad == 0, [NSString stringWithFormat:
		    @"render tri_vs/tri_fs_colour: %u texels wrong (status %ld)", bad, (long)cb.status]);
	}

	MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
	vd.attributes[0].format = MTLVertexFormatFloat3;
	vd.attributes[0].offset = 0;
	vd.attributes[0].bufferIndex = 0;
	vd.attributes[1].format = MTLVertexFormatUChar4Normalized;
	vd.attributes[1].offset = 12;
	vd.attributes[1].bufferIndex = 0;
	vd.layouts[0].stride = 16;
	vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
	pso = renderPipeline(dev, lib, @"tri_vs_depth", @"tri_fs_colour", vd, YES);
	MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
	dsd.depthCompareFunction = MTLCompareFunctionLess;
	dsd.depthWriteEnabled = YES;
	id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor: dsd];
	expect(dss != nil, @"newDepthStencilStateWithDescriptor Less, writes");
	id<MTLTexture> depth = target(dev, MTLPixelFormatDepth32Float);
	expect(depth != nil, @"render target Depth32Float");
	if (!pso || !dss || !depth || !colour)
		return;
	struct { float x, y, z; uint32_t c; } v[12];
	const float x1[3] = {1, 1, 0}, z[3] = {0.5f, 0.8f, 0.2f};
	const uint32_t c[3] = {rgba(0, 255, 0, 255), rgba(255, 0, 0, 255), rgba(0, 0, 255, 255)};
	for (unsigned q = 0; q < 3; q++) {
		for (unsigned i = 0; i < 4; i++) {
			v[q * 4 + i].x = (i & 1) ? x1[q] : -1;
			v[q * 4 + i].y = (i & 2) ? 1 : -1;
			v[q * 4 + i].z = z[q];
			v[q * 4 + i].c = c[q];
		}
	}
	const uint16_t idx[6] = {0, 1, 2, 2, 1, 3};
	id<MTLBuffer> vb = [dev newBufferWithBytes: v length: sizeof(v) options: MTLResourceStorageModeShared];
	id<MTLBuffer> ib = [dev newBufferWithBytes: idx length: sizeof(idx) options: MTLResourceStorageModeShared];
	MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
	rp.colorAttachments[0].texture = colour;
	rp.colorAttachments[0].loadAction = MTLLoadActionClear;
	rp.colorAttachments[0].storeAction = MTLStoreActionStore;
	rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
	rp.depthAttachment.texture = depth;
	rp.depthAttachment.loadAction = MTLLoadActionClear;
	rp.depthAttachment.storeAction = MTLStoreActionDontCare;
	rp.depthAttachment.clearDepth = 1.0;
	id<MTLCommandBuffer> cb = [queue commandBuffer];
	id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor: rp];
	[enc setRenderPipelineState: pso];
	[enc setDepthStencilState: dss];
	[enc setVertexBuffer: vb offset: 0 atIndex: 0];
	for (unsigned q = 0; q < 3; q++)
		[enc drawIndexedPrimitives: MTLPrimitiveTypeTriangle indexCount: 6
		    indexType: MTLIndexTypeUInt16 indexBuffer: ib indexBufferOffset: 0
		    instanceCount: 1 baseVertex: q * 4 baseInstance: 0];
	[enc endEncoding];
	[cb commit];
	[cb waitUntilCompleted];
	BOOL done = cb.status == MTLCommandBufferStatusCompleted;
	unsigned bad = done ? compare(colour, ^uint32_t(unsigned x, unsigned y) {
		return x < S / 2 ? rgba(0, 0, 255, 255) : rgba(0, 255, 0, 255);
	}, 0, NO) : S * S;
	expect(done && bad == 0, [NSString stringWithFormat:
	    @"render tri_vs_depth indexed, depth Less: %u texels wrong (status %ld)", bad, (long)cb.status]);
}

/* indirect dispatches and draws, their arguments read by the GPU after a
 * kernel earlier in the same command buffer copied them into place
 * (copy_words): grid_size launched as {4, 1, 1} threadgroups of 64 (the
 * kernel sees the count); tri_vs_bases drawn with {3 vertices, 1 instance,
 * vertexStart 6, baseInstance 9} and, indexed, {3 indices, 1 instance,
 * indexStart 2, baseVertex 5, baseInstance 4}: tri_vs's triangle coloured
 * (6, 9, 0) and (5, 4, 0) */
static void
indirect(id<MTLDevice> dev, id<MTLLibrary> lib, id<MTLLibrary> tri)
{
	NSError *err = nil;
	id<MTLFunction> copyFn = [lib newFunctionWithName: @"copy_words"];
	id<MTLFunction> gridFn = [lib newFunctionWithName: @"grid_size"];
	id<MTLComputePipelineState> copy = copyFn ?
	    [dev newComputePipelineStateWithFunction: copyFn error: &err] : nil;
	id<MTLComputePipelineState> grid = gridFn ?
	    [dev newComputePipelineStateWithFunction: gridFn error: &err] : nil;
	id<MTLRenderPipelineState> pso = renderPipeline(dev, tri, @"tri_vs_bases", @"tri_fs_colour", nil, NO);
	id<MTLTexture> colour[2] = {target(dev, MTLPixelFormatRGBA8Unorm),
	    target(dev, MTLPixelFormatRGBA8Unorm)};
	expect(copy && grid, [NSString stringWithFormat: @"copy_words, grid_size: compute pipelines (%@)",
	    err ? err.localizedDescription : @"no error"]);
	if (!copy || !grid || !pso || !colour[0] || !colour[1])
		return;

	const uint32_t src[16] = {4, 1, 1, 0, 3, 1, 6, 9, 3, 1, 2, 5, 4};
	const uint16_t idx[6] = {9, 9, 0, 1, 2, 9};
	id<MTLBuffer> srcb = [dev newBufferWithBytes: src length: sizeof(src)
	    options: MTLResourceStorageModeShared];
	id<MTLBuffer> args = [dev newBufferWithLength: sizeof(src) options: MTLResourceStorageModeShared];
	id<MTLBuffer> ib = [dev newBufferWithBytes: idx length: sizeof(idx)
	    options: MTLResourceStorageModeShared];
	id<MTLBuffer> outb = [dev newBufferWithLength: 2 * N * 4 options: MTLResourceStorageModeShared];
	memset(args.contents, 0, sizeof(src));
	memset(outb.contents, 0xa5, 2 * N * 4);

	id<MTLCommandBuffer> cb = [[dev newCommandQueue] commandBuffer];
	id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
	[ce setComputePipelineState: copy];
	[ce setBuffer: srcb offset: 0 atIndex: 0];
	[ce setBuffer: args offset: 0 atIndex: 1];
	[ce dispatchThreads: MTLSizeMake(16, 1, 1) threadsPerThreadgroup: MTLSizeMake(16, 1, 1)];
	[ce setComputePipelineState: grid];
	[ce setBuffer: outb offset: 0 atIndex: 1];
	[ce dispatchThreadgroupsWithIndirectBuffer: args indirectBufferOffset: 0
	    threadsPerThreadgroup: MTLSizeMake(64, 1, 1)];
	[ce endEncoding];
	for (unsigned k = 0; k < 2; k++) {
		MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
		rp.colorAttachments[0].texture = colour[k];
		rp.colorAttachments[0].loadAction = MTLLoadActionClear;
		rp.colorAttachments[0].storeAction = MTLStoreActionStore;
		rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
		id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor: rp];
		[re setRenderPipelineState: pso];
		if (k == 0)
			[re drawPrimitives: MTLPrimitiveTypeTriangle indirectBuffer: args
			    indirectBufferOffset: 16];
		else
			[re drawIndexedPrimitives: MTLPrimitiveTypeTriangle indexType: MTLIndexTypeUInt16
			    indexBuffer: ib indexBufferOffset: 0 indirectBuffer: args indirectBufferOffset: 32];
		[re endEncoding];
	}
	[cb commit];
	[cb waitUntilCompleted];
	BOOL done = cb.status == MTLCommandBufferStatusCompleted;
	expect(done, [NSString stringWithFormat: @"indirect: command buffer completed (status %ld, error %@)",
	    (long)cb.status, cb.error]);
	if (!done)
		return;

	const uint32_t *out = outb.contents;
	unsigned bad = 0;
	for (unsigned i = 0; i < 2 * N; i++) {
		const uint32_t want = i < N ? i + 1000 * 4 + 1000000 * N : 0xa5a5a5a5;
		if (out[i] != want && bad++ < 4)
			printf("  out[%u] = %#x, expected %#x\n", i, out[i], want);
	}
	expect(bad == 0, [NSString stringWithFormat:
	    @"dispatchThreadgroups indirect, GPU-written {4,1,1}: %u of %u words wrong", bad, 2 * N]);
	const uint32_t want[2] = {rgba(6, 9, 0, 255), rgba(5, 4, 0, 255)};
	for (unsigned k = 0; k < 2; k++) {
		const uint32_t lit = want[k];
		bad = compare(colour[k], ^uint32_t(unsigned x, unsigned y) {
			return x < y ? lit : rgba(0, 0, 0, 255);
		}, 1, YES);
		expect(bad == 0, [NSString stringWithFormat: @"%@ indirect, GPU-written arguments: %u texels wrong",
		    k ? @"drawIndexedPrimitives" : @"drawPrimitives", bad]);
	}
}

/*
 * primitiveRestart: an indexed triangle strip of two quads, x -1..-0.5 and
 * 0.5..1, split by the all-ones index (Metal restarts every indexed strip
 * there), drawn with 16-bit then 32-bit indices in one pass, so the
 * stream's restart index changes between them.  Only the quads may be lit;
 * drawn through the restart index as one strip, triangles cross the gap.
 * RenderBox draws its shapes so: the Dock's icon glyphs came out as shards.
 */
static void
primitiveRestart(id<MTLDevice> dev, id<MTLLibrary> lib)
{
	MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
	vd.attributes[0].format = MTLVertexFormatFloat3;
	vd.attributes[0].offset = 0;
	vd.attributes[0].bufferIndex = 0;
	vd.attributes[1].format = MTLVertexFormatUChar4Normalized;
	vd.attributes[1].offset = 12;
	vd.attributes[1].bufferIndex = 0;
	vd.layouts[0].stride = 16;
	vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
	id<MTLRenderPipelineState> pso = renderPipeline(dev, lib, @"tri_vs_depth", @"tri_fs_colour",
	    vd, NO);
	if (!pso)
		return;
	struct { float x, y, z; uint32_t c; } v[8];
	const float x0[2] = {-1, 0.5f}, x1[2] = {-0.5f, 1};
	for (unsigned q = 0; q < 2; q++)
		for (unsigned i = 0; i < 4; i++) {
			v[q * 4 + i].x = (i & 1) ? x1[q] : x0[q];
			v[q * 4 + i].y = (i & 2) ? 1 : -1;
			v[q * 4 + i].z = 0.5f;
			v[q * 4 + i].c = rgba(0, 255, 0, 255);
		}
	const uint16_t idx16[9] = {0, 1, 2, 3, 0xffff, 4, 5, 6, 7};
	const uint32_t idx32[9] = {0, 1, 2, 3, 0xffffffffu, 4, 5, 6, 7};
	id<MTLBuffer> vb = [dev newBufferWithBytes: v length: sizeof(v) options: MTLResourceStorageModeShared];
	id<MTLBuffer> ib16 = [dev newBufferWithBytes: idx16 length: sizeof(idx16)
	    options: MTLResourceStorageModeShared];
	id<MTLBuffer> ib32 = [dev newBufferWithBytes: idx32 length: sizeof(idx32)
	    options: MTLResourceStorageModeShared];
	for (unsigned k = 0; k < 3; k++) {
		id<MTLTexture> colour = target(dev, MTLPixelFormatRGBA8Unorm);
		MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
		rp.colorAttachments[0].texture = colour;
		rp.colorAttachments[0].loadAction = MTLLoadActionClear;
		rp.colorAttachments[0].storeAction = MTLStoreActionStore;
		rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
		id<MTLCommandBuffer> cb = [[dev newCommandQueue] commandBuffer];
		id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor: rp];
		[re setRenderPipelineState: pso];
		[re setVertexBuffer: vb offset: 0 atIndex: 0];
		/* k 0: 16-bit; 1: 32-bit; 2: 16-bit, 32-bit, 16-bit in one pass */
		for (unsigned d = 0; d < (k == 2 ? 3 : 1); d++) {
			const bool wide = k == 1 || (k == 2 && d == 1);
			[re drawIndexedPrimitives: MTLPrimitiveTypeTriangleStrip indexCount: 9
			    indexType: wide ? MTLIndexTypeUInt32 : MTLIndexTypeUInt16
			    indexBuffer: wide ? ib32 : ib16 indexBufferOffset: 0];
		}
		[re endEncoding];
		[cb commit];
		[cb waitUntilCompleted];
		BOOL done = cb.status == MTLCommandBufferStatusCompleted;
		unsigned bad = done ? compare(colour, ^uint32_t(unsigned x, unsigned y) {
			(void)y;
			return x < 16 || x >= 48 ? rgba(0, 255, 0, 255) : rgba(0, 0, 0, 255);
		}, 1, YES) : S * S;
		expect(done && bad == 0, [NSString stringWithFormat:
		    @"primitive restart, indexed triangle strip (%s): %u texels wrong",
		    k == 0 ? "16-bit" : k == 1 ? "32-bit" : "16, 32, 16-bit in one pass", bad]);
	}
}

/* heaps: an automatic shared heap's buffers through mul_add (out[i] =
 * in[i] * 3 + 7) and its texture as a render target (tri_vs/tri_fs_colour's
 * triangle), the heap's accounting (usedSize, a released buffer's room used
 * again); a placement heap's two buffers at one offset alias */
static void
heaps(id<MTLDevice> dev, id<MTLLibrary> lib, id<MTLLibrary> tri)
{
	MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
	hd.size = 1 << 20;
	hd.storageMode = MTLStorageModeShared;
	hd.type = MTLHeapTypeAutomatic;
	id<MTLHeap> heap = [dev newHeapWithDescriptor: hd];
	const MTLResourceOptions shared = MTLResourceStorageModeShared;
	MTLSizeAndAlign sa = [dev heapBufferSizeAndAlignWithLength: N * 4 options: shared];
	expect(heap != nil && heap.size >= (1 << 20) && sa.size >= N * 4 && sa.align,
	    [NSString stringWithFormat: @"automatic heap: %lu bytes; a %u-byte buffer takes %lu at %lu",
	    (unsigned long)heap.size, N * 4, (unsigned long)sa.size, (unsigned long)sa.align]);
	if (!heap)
		return;
	id<MTLBuffer> inb = [heap newBufferWithLength: N * 4 options: shared];
	id<MTLBuffer> outb = [heap newBufferWithLength: N * 4 options: shared];
	expect(inb && outb && heap.usedSize == 2 * sa.size && outb.heap == heap,
	    [NSString stringWithFormat: @"two heap buffers: usedSize %lu, offsets %lu, %lu",
	    (unsigned long)heap.usedSize, (unsigned long)inb.heapOffset, (unsigned long)outb.heapOffset]);
	if (!inb || !outb)
		return;
	for (unsigned i = 0; i < N; i++)
		((uint32_t *)inb.contents)[i] = i;
	memset(outb.contents, 0xa5, N * 4);
	BOOL done;
	@autoreleasepool {
		done = dispatch(dev, lib, @"mul_add", ^(id<MTLComputeCommandEncoder> e) {
			[e useHeap: heap];
			[e setBuffer: inb offset: 0 atIndex: 0];
			[e setBuffer: outb offset: 0 atIndex: 1];
		});
	}
	unsigned bad = 0;
	for (unsigned i = 0; done && i < N; i++)
		bad += ((uint32_t *)outb.contents)[i] != i * 3 + 7;
	expect(done && bad == 0, [NSString stringWithFormat: @"mul_add on heap buffers: %u of %u right",
	    done ? N - bad : 0, N]);

	/* a render target from the heap */
	MTLTextureDescriptor *td = [MTLTextureDescriptor
	    texture2DDescriptorWithPixelFormat: MTLPixelFormatRGBA8Unorm width: S height: S mipmapped: NO];
	td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
	td.storageMode = MTLStorageModeShared;
	id<MTLTexture> colour = [heap newTextureWithDescriptor: td];
	id<MTLRenderPipelineState> pso = renderPipeline(dev, tri, @"tri_vs", @"tri_fs_colour", nil, NO);
	expect(colour != nil, [NSString stringWithFormat: @"a heap texture: offset %lu, usedSize %lu",
	    (unsigned long)colour.heapOffset, (unsigned long)heap.usedSize]);
	if (colour && pso) {
		MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
		rp.colorAttachments[0].texture = colour;
		rp.colorAttachments[0].loadAction = MTLLoadActionClear;
		rp.colorAttachments[0].storeAction = MTLStoreActionStore;
		rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
		id<MTLCommandBuffer> cb = [[dev newCommandQueue] commandBuffer];
		id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor: rp];
		[enc setRenderPipelineState: pso];
		[enc drawPrimitives: MTLPrimitiveTypeTriangle vertexStart: 0 vertexCount: 3];
		[enc endEncoding];
		[cb commit];
		[cb waitUntilCompleted];
		bad = compare(colour, ^uint32_t(unsigned x, unsigned y) {
			if (x >= y)
				return rgba(0, 0, 0, 255);
			double nx = (x + 0.5) / 32 - 1, ny = 1 - (y + 0.5) / 32;
			double g = (nx + 1) / 2, b = (ny + 1) / 2, r = 1 - g - b;
			return rgba(r * 255 + 0.5, g * 255 + 0.5, b * 255 + 0.5, 255);
		}, 2, YES);
		expect(cb.status == MTLCommandBufferStatusCompleted && bad == 0,
		    [NSString stringWithFormat: @"render into a heap texture: %u texels wrong", bad]);
	}

	/* a released buffer's room is used again */
	const NSUInteger before = heap.usedSize, inOffset = inb.heapOffset;
	inb = nil;
	const NSUInteger after = heap.usedSize;
	id<MTLBuffer> again = [heap newBufferWithLength: N * 4 options: shared];
	expect(after == before - sa.size && again && again.heapOffset == inOffset,
	    [NSString stringWithFormat: @"release: usedSize %lu -> %lu, the new buffer at %lu (was %lu)",
	    (unsigned long)before, (unsigned long)after, (unsigned long)again.heapOffset, (unsigned long)inOffset]);

	/* placement: two buffers at one offset are one memory */
	hd.type = MTLHeapTypePlacement;
	hd.size = 1 << 16;
	id<MTLHeap> placement = [dev newHeapWithDescriptor: hd];
	id<MTLBuffer> a = [placement newBufferWithLength: 256 options: shared offset: 1024];
	id<MTLBuffer> b = [placement newBufferWithLength: 256 options: shared offset: 1024];
	if (a && b)
		((uint32_t *)a.contents)[5] = 0x12345678;
	expect(a && b && ((uint32_t *)b.contents)[5] == 0x12345678 && b.heapOffset == 1024 && b.isAliasable &&
	    placement.usedSize == 0, @"placement heap: buffers at one offset alias");
}

/* blits (MTLBlitCommandEncoder, as WoW uses it): buffer copies with guard
 * bytes either side (16-byte and byte-granular kernels, partial last
 * workgroups), buffer -> texture regions, texture -> buffer and texture ->
 * texture, checked against getBytes (the CPU's detiling); mipmaps of a
 * checker (exact averages) and of an odd-sized constant texture; a fill */
static void
blits(id<MTLDevice> dev)
{
	id<MTLCommandQueue> queue = [dev newCommandQueue];
	const MTLResourceOptions shared = MTLResourceStorageModeShared;
	BOOL (^run)(void (^)(id<MTLBlitCommandEncoder>)) = ^BOOL(void (^encode)(id<MTLBlitCommandEncoder>)) {
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
		if (!e)
			return NO;
		encode(e);
		[e endEncoding];
		[cb commit];
		[cb waitUntilCompleted];
		return cb.status == MTLCommandBufferStatusCompleted;
	};

	/* buffer copies: 4096 bytes 16-aligned, then 1000 bytes from +3 to +5 */
	id<MTLBuffer> a = [dev newBufferWithLength: 8192 options: shared];
	id<MTLBuffer> b = [dev newBufferWithLength: 8192 options: shared];
	for (unsigned i = 0; i < 8192; i++)
		((uint8_t *)a.contents)[i] = (uint8_t)(i * 7 + 1);
	memset(b.contents, 0xee, 8192);
	BOOL done = run(^(id<MTLBlitCommandEncoder> e) {
		[e copyFromBuffer: a sourceOffset: 16 toBuffer: b destinationOffset: 32 size: 4096];
		[e copyFromBuffer: a sourceOffset: 4099 toBuffer: b destinationOffset: 5005 size: 1000];
	});
	const uint8_t *bb = b.contents, *ab = a.contents;
	unsigned bad = 0;
	for (unsigned i = 0; i < 8192; i++) {
		uint8_t want = i >= 32 && i < 32 + 4096 ? ab[i - 32 + 16]
		             : i >= 5005 && i < 6005 ? ab[i - 5005 + 4099] : 0xee;
		bad += bb[i] != want;
	}
	expect(done && bad == 0, [NSString stringWithFormat:
	    @"copyFromBuffer:toBuffer: 16-byte and byte copies, guards intact: %u bytes wrong", bad]);

	/* buffer -> texture: all of a 64x64 RGBA8 from tight rows, then a
	 * 40x30 region at (10, 20) from rows of 256 bytes */
	MTLTextureDescriptor *td = [MTLTextureDescriptor
	    texture2DDescriptorWithPixelFormat: MTLPixelFormatRGBA8Unorm width: 64 height: 64 mipmapped: NO];
	td.storageMode = MTLStorageModeShared;
	td.usage = MTLTextureUsageShaderRead;
	id<MTLTexture> t = [dev newTextureWithDescriptor: td];
	id<MTLTexture> t2 = [dev newTextureWithDescriptor: td];
	id<MTLBuffer> full = [dev newBufferWithLength: 64 * 64 * 4 options: shared];
	id<MTLBuffer> region = [dev newBufferWithLength: 256 * 30 options: shared];
	for (unsigned i = 0; i < 64 * 64; i++)
		((uint32_t *)full.contents)[i] = 0xff000000u | i;
	for (unsigned y = 0; y < 30; y++)
		for (unsigned x = 0; x < 64; x++)
			((uint32_t *)region.contents)[y * 64 + x] = x < 40 ? 0x80000000u | (y << 8) | x : 0xdeadbeefu;
	id<MTLBuffer> back = [dev newBufferWithLength: 64 * 64 * 4 options: shared];
	memset(back.contents, 0, 64 * 64 * 4);
	done = run(^(id<MTLBlitCommandEncoder> e) {
		[e copyFromBuffer: full sourceOffset: 0 sourceBytesPerRow: 256 sourceBytesPerImage: 256 * 64
		    sourceSize: MTLSizeMake(64, 64, 1) toTexture: t destinationSlice: 0 destinationLevel: 0
		    destinationOrigin: MTLOriginMake(0, 0, 0)];
		[e copyFromBuffer: region sourceOffset: 0 sourceBytesPerRow: 256 sourceBytesPerImage: 256 * 30
		    sourceSize: MTLSizeMake(40, 30, 1) toTexture: t destinationSlice: 0 destinationLevel: 0
		    destinationOrigin: MTLOriginMake(10, 20, 0)];
		[e copyFromTexture: t sourceSlice: 0 sourceLevel: 0 sourceOrigin: MTLOriginMake(0, 0, 0)
		    sourceSize: MTLSizeMake(64, 64, 1) toBuffer: back destinationOffset: 0
		    destinationBytesPerRow: 256 destinationBytesPerImage: 256 * 64];
		[e copyFromTexture: t sourceSlice: 0 sourceLevel: 0 sourceOrigin: MTLOriginMake(8, 16, 0)
		    sourceSize: MTLSizeMake(48, 40, 1) toTexture: t2 destinationSlice: 0 destinationLevel: 0
		    destinationOrigin: MTLOriginMake(4, 2, 0)];
	});
	static uint32_t got[64 * 64], got2[64 * 64];
	[t getBytes: got bytesPerRow: 256 fromRegion: MTLRegionMake2D(0, 0, 64, 64) mipmapLevel: 0];
	[t2 getBytes: got2 bytesPerRow: 256 fromRegion: MTLRegionMake2D(0, 0, 64, 64) mipmapLevel: 0];
	unsigned badUp = 0, badDown = 0, badCopy = 0;
	for (unsigned y = 0; y < 64; y++) {
		for (unsigned x = 0; x < 64; x++) {
			const BOOL in = x >= 10 && x < 50 && y >= 20 && y < 50;
			const uint32_t want = in ? 0x80000000u | ((y - 20) << 8) | (x - 10) : 0xff000000u | (y * 64 + x);
			badUp += got[y * 64 + x] != want;
			badDown += ((uint32_t *)back.contents)[y * 64 + x] != got[y * 64 + x];
			if (x >= 4 && x < 52 && y >= 2 && y < 42)
				badCopy += got2[y * 64 + x] != got[(y - 2 + 16) * 64 + (x - 4 + 8)];
		}
	}
	expect(done && badUp == 0, [NSString stringWithFormat:
	    @"copyFromBuffer:toTexture: whole and a region at (10, 20): %u texels wrong", badUp]);
	expect(done && badDown == 0, [NSString stringWithFormat:
	    @"copyFromTexture:toBuffer: equals getBytes: %u texels differ", badDown]);
	expect(done && badCopy == 0, [NSString stringWithFormat:
	    @"copyFromTexture:toTexture: a 48x40 region: %u texels wrong", badCopy]);

	/* mipmaps: a 64x64 checker of 0 and 254 averages to 127 at every level;
	 * a 13x7 texture of (77, 33, 200, 255) keeps that colour at every level */
	MTLTextureDescriptor *md = [MTLTextureDescriptor
	    texture2DDescriptorWithPixelFormat: MTLPixelFormatRGBA8Unorm width: 64 height: 64 mipmapped: YES];
	md.storageMode = MTLStorageModeShared;
	md.usage = MTLTextureUsageShaderRead;
	id<MTLTexture> mip = [dev newTextureWithDescriptor: md];
	for (unsigned i = 0; i < 64 * 64; i++)
		got[i] = ((i % 64 + i / 64) & 1) ? 0xfefefefeu : 0;
	[mip replaceRegion: MTLRegionMake2D(0, 0, 64, 64) mipmapLevel: 0 withBytes: got bytesPerRow: 256];
	MTLTextureDescriptor *od = [MTLTextureDescriptor
	    texture2DDescriptorWithPixelFormat: MTLPixelFormatRGBA8Unorm width: 13 height: 7 mipmapped: YES];
	od.storageMode = MTLStorageModeShared;
	od.usage = MTLTextureUsageShaderRead;
	id<MTLTexture> odd = [dev newTextureWithDescriptor: od];
	for (unsigned i = 0; i < 13 * 7; i++)
		got[i] = 0xffc8214du;
	[odd replaceRegion: MTLRegionMake2D(0, 0, 13, 7) mipmapLevel: 0 withBytes: got bytesPerRow: 13 * 4];
	done = run(^(id<MTLBlitCommandEncoder> e) {
		[e generateMipmapsForTexture: mip];
		[e generateMipmapsForTexture: odd];
	});
	bad = 0;
	for (unsigned level = 1; level < mip.mipmapLevelCount; level++) {
		const unsigned s = 64 >> level;
		[mip getBytes: got bytesPerRow: s * 4 fromRegion: MTLRegionMake2D(0, 0, s, s) mipmapLevel: level];
		for (unsigned i = 0; i < s * s; i++)
			bad += got[i] != 0x7f7f7f7fu;
	}
	unsigned badOdd = 0;
	for (unsigned level = 1; level < odd.mipmapLevelCount; level++) {
		const unsigned w = MAX(13u >> level, 1u), h = MAX(7u >> level, 1u);
		[odd getBytes: got bytesPerRow: w * 4 fromRegion: MTLRegionMake2D(0, 0, w, h) mipmapLevel: level];
		for (unsigned i = 0; i < w * h; i++)
			badOdd += got[i] != 0xffc8214du;
	}
	expect(done && bad == 0 && badOdd == 0, [NSString stringWithFormat:
	    @"generateMipmapsForTexture: checker %lu levels (%u texels wrong), 13x7 constant %lu levels (%u wrong)",
	    (unsigned long)mip.mipmapLevelCount, bad, (unsigned long)odd.mipmapLevelCount, badOdd]);

	/* a fill */
	memset(b.contents, 0xee, 8192);
	done = run(^(id<MTLBlitCommandEncoder> e) {
		[e fillBuffer: b range: NSMakeRange(64, 1024) value: 0x5a];
	});
	bad = 0;
	for (unsigned i = 0; i < 8192; i++)
		bad += bb[i] != (i >= 64 && i < 64 + 1024 ? 0x5a : 0xee);
	expect(done && bad == 0, [NSString stringWithFormat: @"fillBuffer: %u bytes wrong", bad]);
}

/* events across two queues: queue A's command buffer waits for the event,
 * then mul_add (mid * 3 + 7); it is committed first. Queue B's then
 * copies src (2i) into mid (copy_words) and signals. A's result is
 * 2i * 3 + 7 only if A's kernel ran after B's. Then one command buffer that
 * signals and waits on its own event between two kernels. */
static void
events(id<MTLDevice> dev, id<MTLLibrary> lib)
{
	NSError *err = nil;
	id<MTLFunction> copyFn = [lib newFunctionWithName: @"copy_words"];
	id<MTLFunction> mulFn = [lib newFunctionWithName: @"mul_add"];
	id<MTLComputePipelineState> copy = [dev newComputePipelineStateWithFunction: copyFn error: &err];
	id<MTLComputePipelineState> mul = [dev newComputePipelineStateWithFunction: mulFn error: &err];
	id<MTLEvent> event = [dev newEvent];
	expect(copy && mul && event, @"events: pipelines and newEvent");
	if (!copy || !mul || !event)
		return;
	uint32_t src[N];
	for (unsigned i = 0; i < N; i++)
		src[i] = 2 * i;
	id<MTLBuffer> srcb = [dev newBufferWithBytes: src length: sizeof(src) options: MTLResourceStorageModeShared];
	id<MTLBuffer> mid = [dev newBufferWithLength: sizeof(src) options: MTLResourceStorageModeShared];
	id<MTLBuffer> out = [dev newBufferWithLength: sizeof(src) options: MTLResourceStorageModeShared];
	memset(mid.contents, 0, sizeof(src));
	memset(out.contents, 0xa5, sizeof(src));
	void (^kernel)(id<MTLCommandBuffer>, id<MTLComputePipelineState>, id<MTLBuffer>, id<MTLBuffer>) =
	    ^(id<MTLCommandBuffer> cb, id<MTLComputePipelineState> pso, id<MTLBuffer> in, id<MTLBuffer> o) {
		id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
		[e setComputePipelineState: pso];
		[e setBuffer: in offset: 0 atIndex: 0];
		[e setBuffer: o offset: 0 atIndex: 1];
		[e dispatchThreads: MTLSizeMake(N, 1, 1) threadsPerThreadgroup: MTLSizeMake(64, 1, 1)];
		[e endEncoding];
	};

	id<MTLCommandBuffer> a = [[dev newCommandQueue] commandBuffer];
	[a encodeWaitForEvent: event value: 1];
	kernel(a, mul, mid, out);
	[a commit];
	id<MTLCommandBuffer> b = [[dev newCommandQueue] commandBuffer];
	kernel(b, copy, srcb, mid);
	[b encodeSignalEvent: event value: 1];
	[b commit];
	[a waitUntilCompleted];
	unsigned bad = 0;
	for (unsigned i = 0; i < N; i++)
		bad += ((uint32_t *)out.contents)[i] != 2 * i * 3 + 7;
	expect(a.status == MTLCommandBufferStatusCompleted && bad == 0,
	    [NSString stringWithFormat: @"events across queues: wait committed first, %u of %u right", N - bad, N]);

	/* within one command buffer */
	id<MTLEvent> own = [dev newEvent];
	memset(mid.contents, 0, sizeof(src));
	memset(out.contents, 0xa5, sizeof(src));
	id<MTLCommandBuffer> c = [[dev newCommandQueue] commandBuffer];
	kernel(c, copy, srcb, mid);
	[c encodeSignalEvent: own value: 5];
	[c encodeWaitForEvent: own value: 5];
	kernel(c, mul, mid, out);
	[c commit];
	[c waitUntilCompleted];
	bad = 0;
	for (unsigned i = 0; i < N; i++)
		bad += ((uint32_t *)out.contents)[i] != 2 * i * 3 + 7;
	expect(c.status == MTLCommandBufferStatusCompleted && bad == 0,
	    [NSString stringWithFormat: @"signal then wait in one command buffer: %u of %u right", N - bad, N]);
}

/* an indirect command buffer encoded by a kernel, as WoW does it
 * (tritest.metal icb_encode: command 0 a draw with vertexStart 6 /
 * baseInstance 9, command 1 indexed from a kernel-chosen pointer with
 * baseVertex 5 / baseInstance 4, command 2 empty, the range {1, 1}),
 * executed with tri_vs_bases in three passes of the same command buffer:
 * withRange {0, 1} (6, 9, 0), the GPU's range (5, 4, 0), {2, 1} nothing */
static void
icb(id<MTLDevice> dev, id<MTLLibrary> tri)
{
	NSError *err = nil;
	id<MTLFunction> fn = [tri newFunctionWithName: @"icb_encode"];
	id<MTLComputePipelineState> encode = fn ? [dev newComputePipelineStateWithFunction: fn error: &err] : nil;
	id<MTLArgumentEncoder> ae = [fn newArgumentEncoderWithBufferIndex: 0];
	id<MTLRenderPipelineState> pso = renderPipeline(dev, tri, @"tri_vs_bases", @"tri_fs_colour", nil, NO);
	MTLIndirectCommandBufferDescriptor *icbd = [MTLIndirectCommandBufferDescriptor new];
	icbd.commandTypes = MTLIndirectCommandTypeDraw | MTLIndirectCommandTypeDrawIndexed;
	icbd.inheritBuffers = YES;
	icbd.inheritPipelineState = YES;
	id<MTLIndirectCommandBuffer> commands = [dev newIndirectCommandBufferWithDescriptor: icbd
	    maxCommandCount: 3 options: MTLResourceStorageModeShared];
	expect(encode != nil && ae != nil && commands != nil,
	    [NSString stringWithFormat: @"icb_encode pipeline, argument encoder (%lu bytes), indirect command buffer (%lu commands)",
	    (unsigned long)ae.encodedLength, (unsigned long)commands.size]);
	if (!encode || !ae || !commands || !pso)
		return;

	id<MTLBuffer> args = [dev newBufferWithLength: ae.encodedLength options: MTLResourceStorageModeShared];
	const uint32_t idx[6] = {9, 9, 0, 1, 2, 9};
	id<MTLBuffer> ib = [dev newBufferWithBytes: idx length: sizeof(idx) options: MTLResourceStorageModeShared];
	id<MTLBuffer> range = [dev newBufferWithLength: 8 options: MTLResourceStorageModeShared];
	memset(range.contents, 0, 8);
	[ae setArgumentBuffer: args offset: 0];
	[ae setIndirectCommandBuffer: commands atIndex: 0];
	const uint32_t triangle = MTLPrimitiveTypeTriangle;
	id<MTLTexture> colour[3] = {target(dev, MTLPixelFormatRGBA8Unorm), target(dev, MTLPixelFormatRGBA8Unorm),
	    target(dev, MTLPixelFormatRGBA8Unorm)};

	id<MTLCommandBuffer> cb = [[dev newCommandQueue] commandBuffer];
	id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
	[ce setComputePipelineState: encode];
	[ce setBuffer: args offset: 0 atIndex: 0];
	[ce setBuffer: ib offset: 0 atIndex: 1];
	[ce setBuffer: range offset: 0 atIndex: 2];
	[ce setBytes: &triangle length: 4 atIndex: 3];
	[ce useResource: commands usage: MTLResourceUsageWrite];
	[ce dispatchThreadgroups: MTLSizeMake(1, 1, 1) threadsPerThreadgroup: MTLSizeMake(3, 1, 1)];
	[ce endEncoding];
	for (unsigned k = 0; k < 3; k++) {
		MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
		rp.colorAttachments[0].texture = colour[k];
		rp.colorAttachments[0].loadAction = MTLLoadActionClear;
		rp.colorAttachments[0].storeAction = MTLStoreActionStore;
		rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
		id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor: rp];
		[re setRenderPipelineState: pso];
		if (k == 1)
			[re executeCommandsInBuffer: commands indirectBuffer: range indirectBufferOffset: 0];
		else
			[re executeCommandsInBuffer: commands withRange: NSMakeRange(k, 1)];
		[re endEncoding];
	}
	[cb commit];
	[cb waitUntilCompleted];
	BOOL done = cb.status == MTLCommandBufferStatusCompleted;
	const uint32_t *r = range.contents;
	expect(done && r[0] == 1 && r[1] == 1, [NSString stringWithFormat:
	    @"icb_encode: command buffer completed (status %ld), range {%u, %u}", (long)cb.status, r[0], r[1]]);
	if (!done)
		return;
	const uint32_t want[3] = {rgba(6, 9, 0, 255), rgba(5, 4, 0, 255), rgba(0, 0, 0, 255)};
	NSString *how[3] = {@"withRange {0, 1}", @"the GPU's range", @"withRange {2, 1} (empty)"};
	for (unsigned k = 0; k < 3; k++) {
		const uint32_t lit = want[k];
		unsigned bad = compare(colour[k], ^uint32_t(unsigned x, unsigned y) {
			return x < y ? lit : rgba(0, 0, 0, 255);
		}, 1, YES);
		expect(bad == 0, [NSString stringWithFormat: @"executeCommandsInBuffer %@: %u texels wrong", how[k], bad]);
	}
}

/* newLibraryWithSource: (Apple's compiler run natively, else mslc): a kernel
 * whose factors come from preprocessor macros, with no options too, and a
 * source that does not compile, whose error must carry the diagnostic */
static void
source(id<MTLDevice> dev)
{
	NSString *src =
	    @"#include <metal_stdlib>\n"
	    "using namespace metal;\n"
	    "kernel void src_madd(device const uint *in [[buffer(0)]],\n"
	    "    device uint *out [[buffer(1)]], uint id [[thread_position_in_grid]])\n"
	    "{\n"
	    "#ifdef MUL\n"
	    "\tout[id] = in[id] * MUL + ADD;\n"
	    "#else\n"
	    "\tout[id] = in[id] * 2 + 1;\n"
	    "#endif\n"
	    "}\n";
	NSError *err = nil;
	MTLCompileOptions *opts = [MTLCompileOptions new];
	opts.preprocessorMacros = @{ @"MUL": @6, @"ADD": @"2" };
	opts.languageVersion = MTLLanguageVersion2_3;
	id<MTLLibrary> lib = [dev newLibraryWithSource: src options: opts error: &err];
	expect(lib != nil, [NSString stringWithFormat: @"newLibraryWithSource, macros, MSL 2.3 (%@)",
	    err ? err.localizedDescription : @"no error"]);
	if (lib)
		run(dev, lib, @"src_madd", NULL, 6, 2);

	err = nil;
	lib = [dev newLibraryWithSource: src options: nil error: &err];
	expect(lib != nil, [NSString stringWithFormat: @"newLibraryWithSource, no options (%@)",
	    err ? err.localizedDescription : @"no error"]);
	if (lib)
		run(dev, lib, @"src_madd", NULL, 2, 1);

	/* a kernel with scratch: a local array indexed at run time
	 * (VideoToolbox's VTMTSComputeFunction has one); out = in * 6 + 2 */
	err = nil;
	lib = [dev newLibraryWithSource:
	    @"kernel void src_scratch(device const uint *in [[buffer(0)]],\n"
	    "    device uint *out [[buffer(1)]], uint id [[thread_position_in_grid]])\n"
	    "{\n"
	    "\tuint a[96];\n"
	    "\tfor (uint i = 0; i < 96; i++)\n"
	    "\t\ta[(i * 37 + in[id]) % 96] = in[id] * 6 + (i * 37 + in[id]) % 96;\n"
	    "\tuint j = (in[id] ^ id) % 96;\n"
	    "\tout[id] = a[j] - j + 2;\n"
	    "}\n" options: nil error: &err];
	expect(lib != nil, [NSString stringWithFormat: @"newLibraryWithSource, scratch (%@)",
	    err ? err.localizedDescription : @"no error"]);
	if (lib)
		run(dev, lib, @"src_scratch", NULL, 6, 2);

	err = nil;
	lib = [dev newLibraryWithSource: @"kernel void broken( {" options: nil error: &err];
	expect(lib == nil && err != nil &&
	    [err.localizedDescription rangeOfString: @"error"].location != NSNotFound,
	    [NSString stringWithFormat: @"broken source refused with the compiler's message (%@)",
	    err ? [err.localizedDescription substringToIndex: MIN(err.localizedDescription.length, 80)] : @"no error"]);
}

/* A pointer that is null on one path (SetupAssistantSupportUI's textFragment:
 * a glyph pointer into a buffer, null outside the text grid, tested against
 * null in the shader and in a function it calls): `phi ptr [ %gep, ], [ null, ]`.
 * grid = { n, index[0..n-1], words... }; threads < n read words[index[id]],
 * the rest have no pointer. out[id] = 2 * word + id inside, 1007 outside. */
static void
nullphi(id<MTLDevice> dev)
{
	NSString *src =
	    @"#include <metal_stdlib>\n"
	    "using namespace metal;\n"
	    "__attribute__((noinline)) static uint look(device const uint *g, uint i)\n"
	    "{ if (g == nullptr) return 7u; return *g + i; }\n"
	    "kernel void nullphi(device const uint *grid [[buffer(0)]],\n"
	    "    device uint *out [[buffer(1)]], uint id [[thread_position_in_grid]])\n"
	    "{\n"
	    "\tdevice const uint *p = nullptr;\n"
	    "\tif (id < grid[0])\n"
	    "\t\tp = grid + 1 + grid[0] + grid[1 + id];\n"
	    "\tuint v = p == nullptr ? 1000u : *p;\n"
	    "\tout[id] = v + look(p, id);\n"
	    "}\n";
	NSError *err = nil;
	id<MTLLibrary> lib = [dev newLibraryWithSource: src options: nil error: &err];
	expect(lib != nil, [NSString stringWithFormat: @"nullphi: newLibraryWithSource (%@)",
	    err ? err.localizedDescription : @"no error"]);
	if (!lib)
		return;
	id<MTLFunction> fn = [lib newFunctionWithName: @"nullphi"];
	id<MTLComputePipelineState> pso = fn ? [dev newComputePipelineStateWithFunction: fn
	    error: &err] : nil;
	expect(pso != nil, [NSString stringWithFormat: @"nullphi: pipeline (%@)",
	    err ? err.localizedDescription : @"no error"]);
	if (!pso)
		return;
	enum { NT = 64, IN = 40 };   /* threads, threads inside the grid */
	id<MTLBuffer> grid = [dev newBufferWithLength: 4 * (1 + 2 * IN) options: MTLResourceStorageModeShared];
	id<MTLBuffer> out = [dev newBufferWithLength: 4 * NT options: MTLResourceStorageModeShared];
	uint32_t *g = grid.contents;
	g[0] = IN;
	for (unsigned i = 0; i < IN; i++) {
		g[1 + i] = (i * 7) % IN;              /* index */
		g[1 + IN + i] = 100 + 3 * i;           /* word */
	}
	memset(out.contents, 0xab, 4 * NT);
	id<MTLCommandBuffer> cb = [[dev newCommandQueue] commandBuffer];
	id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
	[enc setComputePipelineState: pso];
	[enc setBuffer: grid offset: 0 atIndex: 0];
	[enc setBuffer: out offset: 0 atIndex: 1];
	[enc dispatchThreads: MTLSizeMake(NT, 1, 1) threadsPerThreadgroup: MTLSizeMake(32, 1, 1)];
	[enc endEncoding];
	[cb commit];
	[cb waitUntilCompleted];
	const uint32_t *o = out.contents;
	unsigned bad = 0, first = NT;
	for (unsigned i = 0; i < NT; i++) {
		uint32_t want = i < IN ? 2 * (100 + 3 * ((i * 7) % IN)) + i : 1007;
		if (o[i] != want && bad++ == 0)
			first = i;
	}
	expect(cb.status == MTLCommandBufferStatusCompleted && bad == 0, [NSString stringWithFormat:
	    @"nullphi: a pointer null on one path, tested here and in a callee: %u of %u wrong%@",
	    bad, (unsigned)NT, bad ? [NSString stringWithFormat: @" (first %u: %u)", first, o[first]] : @""]);
}

/* visibility results (occlusion queries; WoW passes a visibilityResultBuffer):
 * tri_vs covers the S x S target's texels x < y (2016, plus whichever of the
 * 64 on the diagonal the fill rule takes). Over a buffer of 0xab bytes:
 * Counting at 8, Boolean at 24, a back-face-culled draw Counting at 40 (0),
 * then a draw with the mode Disabled; slots 0 and 16 are never named and
 * keep their bytes. A second pass counting at 8 again gives the same count
 * (reset, not accumulated). */
static void
visibility(id<MTLDevice> dev, id<MTLLibrary> lib)
{
	id<MTLRenderPipelineState> pso = renderPipeline(dev, lib, @"tri_vs", @"tri_fs_colour", nil, NO);
	id<MTLTexture> colour = target(dev, MTLPixelFormatRGBA8Unorm);
	id<MTLBuffer> vis = [dev newBufferWithLength: 64 options: MTLResourceStorageModeShared];
	if (!pso || !colour || !vis)
		return;
	memset(vis.contents, 0xab, 64);
	id<MTLCommandQueue> queue = [dev newCommandQueue];
	uint64_t counts[2];
	for (unsigned pass = 0; pass < 2; pass++) {
		MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
		rp.colorAttachments[0].texture = colour;
		rp.colorAttachments[0].loadAction = MTLLoadActionClear;
		rp.colorAttachments[0].storeAction = MTLStoreActionStore;
		rp.visibilityResultBuffer = vis;
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor: rp];
		[enc setRenderPipelineState: pso];
		[enc setVisibilityResultMode: MTLVisibilityResultModeCounting offset: 8];
		[enc drawPrimitives: MTLPrimitiveTypeTriangle vertexStart: 0 vertexCount: 3];
		if (pass == 0) {
			[enc setVisibilityResultMode: MTLVisibilityResultModeBoolean offset: 24];
			[enc drawPrimitives: MTLPrimitiveTypeTriangle vertexStart: 0 vertexCount: 3];
			[enc setCullMode: MTLCullModeBack];
			[enc setVisibilityResultMode: MTLVisibilityResultModeCounting offset: 40];
			[enc drawPrimitives: MTLPrimitiveTypeTriangle vertexStart: 0 vertexCount: 3];
			[enc setCullMode: MTLCullModeNone];
			[enc setVisibilityResultMode: MTLVisibilityResultModeDisabled offset: 0];
			[enc drawPrimitives: MTLPrimitiveTypeTriangle vertexStart: 0 vertexCount: 3];
		}
		[enc endEncoding];
		[cb commit];
		[cb waitUntilCompleted];
		expect(cb.status == MTLCommandBufferStatusCompleted,
		    [NSString stringWithFormat: @"visibility pass %u completed (status %ld)", pass, (long)cb.status]);
		const uint64_t *r = vis.contents;
		counts[pass] = r[1];
		if (pass == 0) {
			printf("  visibility: %#llx %#llx %#llx %#llx %#llx %#llx\n", (unsigned long long)r[0],
			    (unsigned long long)r[1], (unsigned long long)r[2], (unsigned long long)r[3],
			    (unsigned long long)r[4], (unsigned long long)r[5]);
			expect(r[1] >= 2016 && r[1] <= 2080, [NSString stringWithFormat:
			    @"visibility Counting: %llu samples (2016-2080)", (unsigned long long)r[1]]);
			expect(r[3] != 0 && r[3] != 0xababababababababull, [NSString stringWithFormat:
			    @"visibility Boolean: %#llx, nonzero", (unsigned long long)r[3]]);
			expect(r[5] == 0, [NSString stringWithFormat: @"visibility of a culled draw: %llu",
			    (unsigned long long)r[5]]);
			expect(r[0] == 0xababababababababull && r[2] == 0xababababababababull,
			    @"visibility: slots never named keep their bytes");
		}
	}
	expect(counts[1] == counts[0], [NSString stringWithFormat:
	    @"visibility reset per pass: %llu then %llu", (unsigned long long)counts[0],
	    (unsigned long long)counts[1]]);
}

/* vertex and fragment programs with scratch (WoW's shaders spill): local
 * arrays indexed at run time live in scratch memory. The triangle x < y of
 * an S x S RGBA8 target, red = 32 * (x % 8), green 255 */
static void
scratch(id<MTLDevice> dev)
{
	NSString *src =
	    @"#include <metal_stdlib>\n"
	    "using namespace metal;\n"
	    "struct V { float4 pos [[position]]; };\n"
	    "vertex V s_vs(uint vid [[vertex_id]], uint base [[base_vertex]])\n"
	    "{ const float2 p[3] = { float2(-1, -1), float2(1, -1), float2(-1, 1) };\n"
	    "  V v; v.pos = float4(p[vid - base], 0, 1); return v; }\n"
	    "fragment float4 s_fs(V in [[stage_in]])\n"
	    "{ const float r[8] = { 0, 32, 64, 96, 128, 160, 192, 224 };\n"
	    "  return float4(r[uint(in.pos.x) % 8] / 255.0, 1, 0, 1); }\n";
	NSError *err = nil;
	id<MTLLibrary> lib = [dev newLibraryWithSource: src options: nil error: &err];
	expect(lib != nil, [NSString stringWithFormat: @"scratch: newLibraryWithSource (%@)",
	    err ? err.localizedDescription : @"no error"]);
	if (!lib)
		return;
	id<MTLRenderPipelineState> pso = renderPipeline(dev, lib, @"s_vs", @"s_fs", nil, NO);
	id<MTLTexture> colour = target(dev, MTLPixelFormatRGBA8Unorm);
	if (!pso || !colour)
		return;
	MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
	rp.colorAttachments[0].texture = colour;
	rp.colorAttachments[0].loadAction = MTLLoadActionClear;
	rp.colorAttachments[0].storeAction = MTLStoreActionStore;
	rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
	id<MTLCommandBuffer> cb = [[dev newCommandQueue] commandBuffer];
	id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor: rp];
	[enc setRenderPipelineState: pso];
	[enc drawPrimitives: MTLPrimitiveTypeTriangle vertexStart: 0 vertexCount: 3];
	[enc endEncoding];
	[cb commit];
	[cb waitUntilCompleted];
	BOOL done = cb.status == MTLCommandBufferStatusCompleted;
	unsigned bad = done ? compare(colour, ^uint32_t(unsigned x, unsigned y) {
		return x < y ? rgba(32 * (x % 8), 255, 0, 255) : rgba(0, 0, 0, 255);
	}, 1, YES) : S * S;
	expect(done && bad == 0, [NSString stringWithFormat:
	    @"scratch: vertex and fragment programs with scratch, %u texels wrong", bad]);
}

/* WoW's own full-screen pipeline (its final pass: the RGBA16Float scene
 * image, gamma-corrected, onto the BGRA8 drawable), from its AIR modules
 * wrapped by Apple's metallib in metal_run_dir()/wowfull-{vs,fs}
 * .metallib: VS [[buffer(1)]] float4 (uv = pos.xy * .xy + .zw), FS
 * [[buffer(0)]] float gamma, texture 0, sampler 0. A 64x64 RGBA16Float of
 * (0.5, 0.25, 1, 1), gamma 1, must come out as BGRA8 (255, 64, 128, 255).
 * The game's shaders are not part of this repository: without those files
 * this check fails and the others still run. */
static void
wowfull(id<MTLDevice> dev)
{
	NSString *dir = metal_run_dir();
	NSError *err = nil;
	id<MTLLibrary> vl = [dev newLibraryWithURL: [NSURL fileURLWithPath:
	    [dir stringByAppendingPathComponent: @"wowfull-vs.metallib"]] error: &err];
	id<MTLLibrary> fl = [dev newLibraryWithURL: [NSURL fileURLWithPath:
	    [dir stringByAppendingPathComponent: @"wowfull-fs.metallib"]] error: &err];
	if (!vl || !fl) {
		printf("  wowfull: no metallibs (%s), skipped\n", err ? err.localizedDescription.UTF8String : "");
		return;
	}
	MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
	pd.vertexFunction = [vl newFunctionWithName: @"_main"];
	pd.fragmentFunction = [fl newFunctionWithName: @"_main"];
	pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
	MTLRenderPipelineReflection *refl = nil;
	id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor: pd
	    options: MTLPipelineOptionArgumentInfo | MTLPipelineOptionBufferTypeInfo reflection: &refl error: &err];
	expect(pso != nil, [NSString stringWithFormat: @"wowfull: WoW's full-screen pipeline (%@)",
	    err ? err.localizedDescription : @"no error"]);
	/* the reflection WoW binds by: vertex buffer 1; fragment buffer 0,
	 * texture 0, sampler 0 */
	NSMutableString *va = [NSMutableString string], *fa = [NSMutableString string];
	for (MTLArgument *a in refl.vertexArguments)
		[va appendFormat: @"%lu:%lu:%@ ", (unsigned long)a.type, (unsigned long)a.index, a.name];
	for (MTLArgument *a in refl.fragmentArguments)
		[fa appendFormat: @"%lu:%lu:%@:len%lu:tt%lu:ptr%d ", (unsigned long)a.type, (unsigned long)a.index,
		    a.name, (unsigned long)a.arrayLength, (unsigned long)a.textureType,
		    a.bufferPointerType ? 1 : 0];
	printf("  wowfull reflection: vertex %s| fragment %s\n", va.UTF8String, fa.UTF8String);
	BOOL vok = refl.vertexArguments.count == 1 && refl.vertexArguments[0].type == MTLArgumentTypeBuffer &&
	    refl.vertexArguments[0].index == 1;
	unsigned fb = 0, ft = 0, fs = 0;
	for (MTLArgument *a in refl.fragmentArguments) {
		fb += a.type == MTLArgumentTypeBuffer && a.index == 0;
		ft += a.type == MTLArgumentTypeTexture && a.index == 0;
		fs += a.type == MTLArgumentTypeSampler && a.index == 0;
	}
	expect(vok && refl.fragmentArguments.count == 3 && fb == 1 && ft == 1 && fs == 1,
	    @"wowfull: pipeline reflection lists the arguments");
	MTLTextureDescriptor *td = [MTLTextureDescriptor
	    texture2DDescriptorWithPixelFormat: MTLPixelFormatRGBA16Float width: 64 height: 64 mipmapped: NO];
	td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
	td.storageMode = MTLStorageModeShared;
	id<MTLTexture> src = [dev newTextureWithDescriptor: td];
	static uint16_t half[64 * 64 * 4];
	for (unsigned i = 0; i < 64 * 64; i++) {
		half[4 * i + 0] = 0x3800; /* 0.5 */
		half[4 * i + 1] = 0x3400; /* 0.25 */
		half[4 * i + 2] = 0x3c00; /* 1 */
		half[4 * i + 3] = 0x3c00;
	}
	[src replaceRegion: MTLRegionMake2D(0, 0, 64, 64) mipmapLevel: 0 withBytes: half bytesPerRow: 64 * 8];
	id<MTLTexture> dst = target(dev, MTLPixelFormatBGRA8Unorm);
	MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
	sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterLinear;
	id<MTLSamplerState> ss = [dev newSamplerStateWithDescriptor: sd];
	if (!pso || !src || !dst || !ss)
		return;
	const float resample[4] = {0.5f, -0.5f, 0.5f, 0.5f};
	const float gamma = 1.0f;
	MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
	rp.colorAttachments[0].texture = dst;
	rp.colorAttachments[0].loadAction = MTLLoadActionClear;
	rp.colorAttachments[0].storeAction = MTLStoreActionStore;
	rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
	id<MTLCommandBuffer> cb = [[dev newCommandQueue] commandBuffer];
	id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor: rp];
	[enc setRenderPipelineState: pso];
	[enc setVertexBytes: resample length: sizeof(resample) atIndex: 1];
	[enc setFragmentBytes: &gamma length: sizeof(gamma) atIndex: 0];
	[enc setFragmentTexture: src atIndex: 0];
	[enc setFragmentSamplerState: ss atIndex: 0];
	[enc drawPrimitives: MTLPrimitiveTypeTriangle vertexStart: 0 vertexCount: 3];
	[enc endEncoding];
	[cb commit];
	[cb waitUntilCompleted];
	static uint32_t px[S * S];
	[dst getBytes: px bytesPerRow: S * 4 fromRegion: MTLRegionMake2D(0, 0, S, S) mipmapLevel: 0];
	printf("  wowfull: texel (32, 32) = %08x, (0, 0) = %08x\n", px[32 * S + 32], px[0]);
	unsigned bad = 0;
	for (unsigned i = 0; i < S * S; i++) {
		const uint32_t p = px[i];
		const int b = p & 0xff, g = (p >> 8) & 0xff, r = (p >> 16) & 0xff, a = p >> 24;
		bad += abs(b - 255) > 1 || abs(g - 64) > 1 || abs(r - 128) > 1 || a != 255;
	}
	expect(cb.status == MTLCommandBufferStatusCompleted && bad == 0,
	    [NSString stringWithFormat: @"wowfull: WoW's full-screen pass, %u texels wrong", bad]);
}

/* a pass with only a depth attachment (WoW's occlusion and shadow passes): a
 * void fragment function, Depth32Float cleared to 1, the triangle x < y at
 * depth 0.25 (Less, writes), its samples counted into a visibility result;
 * the depth read back with getBytes */
static void
depthonly(id<MTLDevice> dev)
{
	NSString *src =
	    @"#include <metal_stdlib>\n"
	    "using namespace metal;\n"
	    "struct V { float4 pos [[position]]; };\n"
	    "vertex V d_vs(uint vid [[vertex_id]])\n"
	    "{ V v; v.pos = float4(vid == 1 ? 1 : -1, vid == 2 ? 1 : -1, 0.25, 1); return v; }\n"
	    "fragment void d_fs() {}\n"
	    "kernel void d_stencil(texture2d<uint> t [[texture(0)]], device uint *out [[buffer(0)]],\n"
	    "    uint id [[thread_position_in_grid]])\n"
	    "{ uint x = (id * 7) % 64, y = (id * 13) % 64; out[id] = t.read(uint2(x, y)).x | (x << 16) | (y << 24); }\n";
	NSError *err = nil;
	id<MTLLibrary> lib = [dev newLibraryWithSource: src options: nil error: &err];
	expect(lib != nil, [NSString stringWithFormat: @"depth only: newLibraryWithSource (%@)",
	    err ? err.localizedDescription : @"no error"]);
	if (!lib)
		return;
	MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
	pd.vertexFunction = [lib newFunctionWithName: @"d_vs"];
	pd.fragmentFunction = [lib newFunctionWithName: @"d_fs"];
	pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
	id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor: pd error: &err];
	expect(pso != nil, [NSString stringWithFormat: @"depth only: render pipeline (%@)",
	    err ? err.localizedDescription : @"no error"]);
	MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
	dsd.depthCompareFunction = MTLCompareFunctionLess;
	dsd.depthWriteEnabled = YES;
	id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor: dsd];
	MTLTextureDescriptor *td = [MTLTextureDescriptor
	    texture2DDescriptorWithPixelFormat: MTLPixelFormatDepth32Float width: S height: S mipmapped: NO];
	td.usage = MTLTextureUsageRenderTarget;
	td.storageMode = MTLStorageModeShared;
	id<MTLTexture> depth = [dev newTextureWithDescriptor: td];
	id<MTLBuffer> vis = [dev newBufferWithLength: 8 options: MTLResourceStorageModeShared];
	if (!pso || !dss || !depth || !vis)
		return;
	memset(vis.contents, 0xab, 8);
	MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
	rp.depthAttachment.texture = depth;
	rp.depthAttachment.loadAction = MTLLoadActionClear;
	rp.depthAttachment.storeAction = MTLStoreActionStore;
	rp.depthAttachment.clearDepth = 1.0;
	rp.visibilityResultBuffer = vis;
	id<MTLCommandBuffer> cb = [[dev newCommandQueue] commandBuffer];
	id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor: rp];
	expect(enc != nil, @"depth only: renderCommandEncoder without a colour attachment");
	[enc setRenderPipelineState: pso];
	[enc setDepthStencilState: dss];
	[enc setVisibilityResultMode: MTLVisibilityResultModeCounting offset: 0];
	[enc drawPrimitives: MTLPrimitiveTypeTriangle vertexStart: 0 vertexCount: 3];
	[enc endEncoding];
	[cb commit];
	[cb waitUntilCompleted];
	expect(cb.status == MTLCommandBufferStatusCompleted,
	    [NSString stringWithFormat: @"depth only: pass completed (status %ld)", (long)cb.status]);
	static float z[S * S];
	[depth getBytes: z bytesPerRow: S * 4 fromRegion: MTLRegionMake2D(0, 0, S, S) mipmapLevel: 0];
	unsigned bad = 0;
	for (unsigned y = 0; y < S; y++) {
		for (unsigned x = 0; x < S; x++) {
			if (x == y)
				continue;
			const float want = x < y ? 0.25f : 1.0f;
			if (z[y * S + x] != want && bad++ < 4)
				printf("  depth (%u, %u) = %g, expected %g\n", x, y, z[y * S + x], want);
		}
	}
	expect(bad == 0, [NSString stringWithFormat: @"depth only: %u depth texels wrong", bad]);
	const uint64_t n = *(const uint64_t *)vis.contents;
	expect(n >= 2016 && n <= 2080, [NSString stringWithFormat:
	    @"depth only: visibility Counting %llu (2016-2080)", (unsigned long long)n]);

	/* the stencil plane through an X32_Stencil8 view (WoW reads it in
	 * shaders): Depth32Float_Stencil8 cleared to stencil 0x37, the triangle
	 * x < y replacing it with 0x42 */
	pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
	pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
	id<MTLRenderPipelineState> spso = [dev newRenderPipelineStateWithDescriptor: pd error: &err];
	MTLStencilDescriptor *sd = [MTLStencilDescriptor new];
	sd.stencilCompareFunction = MTLCompareFunctionAlways;
	sd.depthStencilPassOperation = MTLStencilOperationReplace;
	dsd.frontFaceStencil = sd;
	dsd.backFaceStencil = sd;
	id<MTLDepthStencilState> sdss = [dev newDepthStencilStateWithDescriptor: dsd];
	td.pixelFormat = MTLPixelFormatDepth32Float_Stencil8;
	td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
	td.storageMode = MTLStorageModePrivate;
	id<MTLTexture> ds = [dev newTextureWithDescriptor: td];
	id<MTLTexture> sview = [ds newTextureViewWithPixelFormat: MTLPixelFormatX32_Stencil8];
	expect(spso != nil && ds != nil && sview != nil, @"depth/stencil: pipeline, texture, X32_Stencil8 view");
	if (!spso || !sdss || !sview)
		return;
	rp = [MTLRenderPassDescriptor renderPassDescriptor];
	rp.depthAttachment.texture = ds;
	rp.depthAttachment.loadAction = MTLLoadActionClear;
	rp.depthAttachment.storeAction = MTLStoreActionStore;
	rp.depthAttachment.clearDepth = 1.0;
	rp.stencilAttachment.texture = ds;
	rp.stencilAttachment.loadAction = MTLLoadActionClear;
	rp.stencilAttachment.storeAction = MTLStoreActionStore;
	rp.stencilAttachment.clearStencil = 0x37;
	id<MTLCommandQueue> q = [dev newCommandQueue];
	cb = [q commandBuffer];
	enc = [cb renderCommandEncoderWithDescriptor: rp];
	[enc setRenderPipelineState: spso];
	[enc setDepthStencilState: sdss];
	[enc setStencilReferenceValue: 0x42];
	[enc drawPrimitives: MTLPrimitiveTypeTriangle vertexStart: 0 vertexCount: 3];
	[enc endEncoding];
	[cb commit];
	[cb waitUntilCompleted];
	id<MTLBuffer> sout = [dev newBufferWithLength: N * 4 options: MTLResourceStorageModeShared];
	BOOL done = dispatch(dev, lib, @"d_stencil", ^(id<MTLComputeCommandEncoder> e) {
		[e setTexture: sview atIndex: 0];
		[e setBuffer: sout offset: 0 atIndex: 0];
	});
	const uint32_t *s = sout.contents;
	unsigned sbad = 0;
	for (unsigned i = 0; done && i < N; i++) {
		const unsigned x = (s[i] >> 16) & 0xff, y = s[i] >> 24, v = s[i] & 0xffff;
		if (x == y)
			continue;
		const unsigned want = x < y ? 0x42 : 0x37;
		if (v != want && sbad++ < 4)
			printf("  stencil (%u, %u) = %#x, expected %#x\n", x, y, v, want);
	}
	expect(done && sbad == 0, [NSString stringWithFormat: @"stencil through X32_Stencil8: %u wrong", sbad]);
}

/*
 * CoreAnimation's variable blur (QuartzCore's variable_blur_downsample_frag
 * and variable_blur_frag) builds a mip chain in one texture: each level n+1
 * drawn from level n of the same texture through a constexpr linear sampler
 * (mip nearest, clamp to zero) at level(n), then read at fractional LODs
 * with get_width(lod) and get_num_mip_levels.  Here: a 64x64 RGBA16Float
 * target with 4 levels, level 0 drawn with a linear gradient (r = u, g = v,
 * b = (u + v) / 2, a = 0), levels 1-3 so, alpha + 1 each time.  Bilinear
 * sampling keeps a linear gradient, so every texel of every level holds
 * the gradient at its centre and alpha = its level; nearest filtering, or
 * a level read or laid out wrong, shows as texels off it.  Then a 64x64
 * pass reads the chain at level(2.5), mip linear: the gradient, alpha 2.5
 * (away from the edges, where clamp to edge bends it); and a kernel
 * queries the level count and the size of levels 2 and 3.
 */
/*
 * Derivatives in a fragment shader (CoreAnimation's glass anti-aliases its
 * SDF edges with saturate(-d / fwidth(d) + 0.5): a zero fwidth makes them
 * hard steps).  A 64x64 RGBA16Float pass: r = fwidth(x/4 + y/2) in float,
 * 0.75; g = dfdx of half(u * 16), 0.25; b = dfdy of half(v * 8), 0.125; a =
 * fwidth of a sample of a 64x64 R16Float texture holding u + v (linear
 * sampler), 2/64.  Every pixel.
 */
static void
derivatives(id<MTLDevice> dev)
{
	NSString *src =
	    @"#include <metal_stdlib>\n"
	    "using namespace metal;\n"
	    "struct V { float4 p [[position]]; float2 uv; };\n"
	    "vertex V dv_vs(uint vid [[vertex_id]])\n"
	    "{ float2 q = float2((vid << 1) & 2, vid & 2);\n"
	    "  V o; o.p = float4(q * 2.0 - 1.0, 0, 1); o.uv = float2(q.x, 1.0 - q.y); return o; }\n"
	    "fragment half4 dv_fs(V i [[stage_in]], texture2d<half> t [[texture(0)]])\n"
	    "{ constexpr sampler s(filter::linear, address::clamp_to_edge);\n"
	    "  float f = i.p.x * 0.25 + i.p.y * 0.5;\n"
	    "  half d = t.sample(s, i.uv).r;\n"
	    "  return half4(fwidth(f), dfdx(half(i.uv.x * 16.0)), dfdy(half(i.uv.y * 8.0)), fwidth(d)); }\n";
	NSError *err = nil;
	id<MTLLibrary> lib = [dev newLibraryWithSource: src options: nil error: &err];
	expect(lib != nil, [NSString stringWithFormat: @"derivatives: newLibraryWithSource (%@)",
	    err ? err.localizedDescription : @"no error"]);
	if (!lib)
		return;
	MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
	d.vertexFunction = [lib newFunctionWithName: @"dv_vs"];
	d.fragmentFunction = [lib newFunctionWithName: @"dv_fs"];
	d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
	id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor: d error: &err];
	expect(pso != nil, [NSString stringWithFormat: @"derivatives: pipeline (%@)",
	    err ? err.localizedDescription : @"no error"]);
	if (!pso)
		return;
	MTLTextureDescriptor *td = [MTLTextureDescriptor
	    texture2DDescriptorWithPixelFormat: MTLPixelFormatR16Float width: S height: S
	    mipmapped: NO];
	td.usage = MTLTextureUsageShaderRead;
	td.storageMode = MTLStorageModeShared;
	id<MTLTexture> src2 = [dev newTextureWithDescriptor: td];
	static __fp16 hv[S * S];
	for (unsigned y = 0; y < S; y++)
		for (unsigned x = 0; x < S; x++)
			hv[y * S + x] = (x + 0.5) / S + (y + 0.5) / S;
	[src2 replaceRegion: MTLRegionMake2D(0, 0, S, S) mipmapLevel: 0 withBytes: hv
	    bytesPerRow: S * 2];
	td.pixelFormat = MTLPixelFormatRGBA16Float;
	td.usage = MTLTextureUsageRenderTarget;
	td.storageMode = MTLStorageModeShared;
	id<MTLTexture> out = [dev newTextureWithDescriptor: td];

	id<MTLCommandQueue> queue = [dev newCommandQueue];
	id<MTLCommandBuffer> cb = [queue commandBuffer];
	MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
	rp.colorAttachments[0].texture = out;
	rp.colorAttachments[0].loadAction = MTLLoadActionClear;
	rp.colorAttachments[0].storeAction = MTLStoreActionStore;
	rp.colorAttachments[0].clearColor = MTLClearColorMake(9, 9, 9, 9);
	id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor: rp];
	[enc setRenderPipelineState: pso];
	[enc setFragmentTexture: src2 atIndex: 0];
	[enc drawPrimitives: MTLPrimitiveTypeTriangle vertexStart: 0 vertexCount: 3];
	[enc endEncoding];
	[cb commit];
	[cb waitUntilCompleted];
	static __fp16 got[S * S * 4];
	[out getBytes: got bytesPerRow: S * 8 fromRegion: MTLRegionMake2D(0, 0, S, S) mipmapLevel: 0];
	const double want[4] = { 0.75, 0.25, 0.125, 2.0 / S };
	unsigned bad[4] = { 0, 0, 0, 0 };
	for (unsigned i = 0; cb.status == MTLCommandBufferStatusCompleted && i < S * S; i++)
		for (unsigned c = 0; c < 4; c++)
			if (fabs((double)got[i * 4 + c] - want[c]) > want[c] / 16) {
				if (bad[c]++ < 2)
					printf("  derivatives: pixel %u,%u channel %u = %.5f, expected %.5f\n",
					    i % S, i / S, c, (double)got[i * 4 + c], want[c]);
			}
	expect(cb.status == MTLCommandBufferStatusCompleted && bad[0] + bad[1] + bad[2] + bad[3] == 0,
	    [NSString stringWithFormat: @"derivatives: fwidth float %u, dfdx half %u, dfdy half %u,"
	    " fwidth of a sample %u pixels wrong", bad[0], bad[1], bad[2], bad[3]]);
}

/*
 * A constexpr sampler must not replace an API one: sampler 0 (nearest) bound
 * once, then in the same pass a pipeline whose fragment function has only a
 * constexpr sampler (linear; air_to_nir numbers it 0, after no API ones),
 * then one that samples through sampler 0.  The last draw covers the 8x8
 * target, sampling a 2x1 texture {0, 1}: nearest gives 0 on the left half
 * and 1 on the right.  Indium bound a pipeline's constexpr samplers into the
 * encoder's slots, so the last draw sampled linear (0.125..0.875 in columns
 * 2-5): FaceTime's Dock icon, RenderBox binding its sampler once a pass.
 */
static void
samplerSlots(id<MTLDevice> dev)
{
	enum { W = 8 };
	NSString *src =
	    @"#include <metal_stdlib>\n"
	    "using namespace metal;\n"
	    "struct V { float4 p [[position]]; float2 uv; };\n"
	    "vertex V ss_vs(uint vid [[vertex_id]])\n"
	    "{ float2 q = float2((vid << 1) & 2, vid & 2);\n"
	    "  V o; o.p = float4(q * 2.0 - 1.0, 0, 1); o.uv = float2(q.x, 1.0 - q.y); return o; }\n"
	    "fragment half4 ss_inline(V i [[stage_in]], texture2d<half> t [[texture(0)]])\n"
	    "{ constexpr sampler s(filter::linear, address::clamp_to_edge);\n"
	    "  return t.sample(s, i.uv) + 5.0h; }\n"
	    "fragment half4 ss_api(V i [[stage_in]], texture2d<half> t [[texture(0)]],\n"
	    "    sampler s [[sampler(0)]])\n"
	    "{ return t.sample(s, i.uv); }\n";
	NSError *err = nil;
	id<MTLLibrary> lib = [dev newLibraryWithSource: src options: nil error: &err];
	expect(lib != nil, [NSString stringWithFormat: @"samplerSlots: newLibraryWithSource (%@)",
	    err ? err.localizedDescription : @"no error"]);
	if (!lib)
		return;
	MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
	d.vertexFunction = [lib newFunctionWithName: @"ss_vs"];
	d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
	d.fragmentFunction = [lib newFunctionWithName: @"ss_inline"];
	id<MTLRenderPipelineState> inl = [dev newRenderPipelineStateWithDescriptor: d error: &err];
	d.fragmentFunction = [lib newFunctionWithName: @"ss_api"];
	id<MTLRenderPipelineState> api = [dev newRenderPipelineStateWithDescriptor: d error: &err];
	expect(inl != nil && api != nil, [NSString stringWithFormat: @"samplerSlots: pipelines (%@)",
	    err ? err.localizedDescription : @"no error"]);
	if (!inl || !api)
		return;
	MTLTextureDescriptor *td = [MTLTextureDescriptor
	    texture2DDescriptorWithPixelFormat: MTLPixelFormatR16Float width: 2 height: 1
	    mipmapped: NO];
	td.usage = MTLTextureUsageShaderRead;
	td.storageMode = MTLStorageModeShared;
	id<MTLTexture> t = [dev newTextureWithDescriptor: td];
	const __fp16 tv[2] = { 0, 1 };
	[t replaceRegion: MTLRegionMake2D(0, 0, 2, 1) mipmapLevel: 0 withBytes: tv bytesPerRow: 4];
	td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat: MTLPixelFormatRGBA16Float
	    width: W height: W mipmapped: NO];
	td.usage = MTLTextureUsageRenderTarget;
	td.storageMode = MTLStorageModeShared;
	id<MTLTexture> out = [dev newTextureWithDescriptor: td];
	MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
	sd.minFilter = MTLSamplerMinMagFilterNearest;
	sd.magFilter = MTLSamplerMinMagFilterNearest;
	id<MTLSamplerState> nearest = [dev newSamplerStateWithDescriptor: sd];

	id<MTLCommandQueue> queue = [dev newCommandQueue];
	id<MTLCommandBuffer> cb = [queue commandBuffer];
	MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
	rp.colorAttachments[0].texture = out;
	rp.colorAttachments[0].loadAction = MTLLoadActionClear;
	rp.colorAttachments[0].storeAction = MTLStoreActionStore;
	rp.colorAttachments[0].clearColor = MTLClearColorMake(9, 9, 9, 9);
	id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor: rp];
	[enc setFragmentTexture: t atIndex: 0];
	[enc setFragmentSamplerState: nearest atIndex: 0];
	[enc setRenderPipelineState: inl];
	[enc drawPrimitives: MTLPrimitiveTypeTriangle vertexStart: 0 vertexCount: 3];
	[enc setRenderPipelineState: api];
	[enc drawPrimitives: MTLPrimitiveTypeTriangle vertexStart: 0 vertexCount: 3];
	[enc endEncoding];
	[cb commit];
	[cb waitUntilCompleted];
	static __fp16 got[W * W * 4];
	[out getBytes: got bytesPerRow: W * 8 fromRegion: MTLRegionMake2D(0, 0, W, W) mipmapLevel: 0];
	unsigned bad = 0;
	for (unsigned i = 0; cb.status == MTLCommandBufferStatusCompleted && i < W * W; i++) {
		const double want = i % W < W / 2 ? 0 : 1;
		if ((double)got[i * 4] != want && bad++ < 4)
			printf("  samplerSlots: pixel %u,%u = %.4f, expected %.0f\n", i % W, i / W,
			    (double)got[i * 4], want);
	}
	expect(cb.status == MTLCommandBufferStatusCompleted && bad == 0,
	    [NSString stringWithFormat: @"samplerSlots: API sampler 0 after a pipeline with a "
	    "constexpr sampler: %u of %u pixels wrong", bad, W * W]);
}

/*
 * A command buffer of more passes than one kernel submission holds (64
 * commands, 64 KB: WindowServer's when an app comes to the front): 80
 * render passes, pass i clearing an 8x8 RGBA8 target to red i, a blit
 * reading it back after pass 39 and after pass 79.  Refused whole, the
 * work was dropped: neither copy written.
 */
static void
manyPasses(id<MTLDevice> dev)
{
	MTLTextureDescriptor *td = [MTLTextureDescriptor
	    texture2DDescriptorWithPixelFormat: MTLPixelFormatRGBA8Unorm width: 8 height: 8
	    mipmapped: NO];
	td.usage = MTLTextureUsageRenderTarget;
	td.storageMode = MTLStorageModePrivate;
	id<MTLTexture> t = [dev newTextureWithDescriptor: td];
	id<MTLBuffer> rb = [dev newBufferWithLength: 2 * 8 * 8 * 4 options: MTLResourceStorageModeShared];
	memset(rb.contents, 0xee, rb.length);
	id<MTLCommandQueue> queue = [dev newCommandQueue];
	id<MTLCommandBuffer> cb = [queue commandBuffer];
	for (unsigned i = 0; i < 80; i++) {
		MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
		rp.colorAttachments[0].texture = t;
		rp.colorAttachments[0].loadAction = MTLLoadActionClear;
		rp.colorAttachments[0].storeAction = MTLStoreActionStore;
		rp.colorAttachments[0].clearColor = MTLClearColorMake(i / 255.0, 0, 0, 1);
		[[cb renderCommandEncoderWithDescriptor: rp] endEncoding];
		if (i == 39 || i == 79) {
			id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
			[be copyFromTexture: t sourceSlice: 0 sourceLevel: 0
			    sourceOrigin: MTLOriginMake(0, 0, 0) sourceSize: MTLSizeMake(8, 8, 1)
			    toBuffer: rb destinationOffset: i == 39 ? 0 : 256
			    destinationBytesPerRow: 32 destinationBytesPerImage: 256];
			[be endEncoding];
		}
	}
	[cb commit];
	[cb waitUntilCompleted];
	const uint32_t *v = rb.contents;
	unsigned bad = 0;
	for (unsigned k = 0; k < 128; k++)
		bad += v[k] != rgba(k < 64 ? 39 : 79, 0, 0, 255);
	expect(cb.status == MTLCommandBufferStatusCompleted && bad == 0, [NSString stringWithFormat:
	    @"80 render passes in one command buffer: %u of 128 texels wrong (%08x, %08x)",
	    bad, v[0], v[64]]);
}

/*
 * CoreAnimation's menu-bar pass: a BGRA8 target 0 (loaded) and an
 * RGBA16Float target 1 (load and store DontCare, the pass's scratch); a
 * draw writes only [[color(1)]] (a mask: alpha = u), then a draw of another
 * pipeline reads both by framebuffer fetch and writes target 0: r = the
 * mask, g = target 0's g (cleared 0.5), b = target 1's b (0.25).  At 64x64
 * and at the menu bar's 2880x60.
 */
static void
fetchColor1(id<MTLDevice> dev)
{
	NSString *src =
	    @"#include <metal_stdlib>\n"
	    "using namespace metal;\n"
	    "struct V { float4 p [[position]]; float2 uv; };\n"
	    "vertex V fc_vs(uint vid [[vertex_id]])\n"
	    "{ float2 q = float2((vid << 1) & 2, vid & 2);\n"
	    "  V o; o.p = float4(q * 2.0 - 1.0, 0, 1); o.uv = float2(q.x, 1.0 - q.y); return o; }\n"
	    "struct M { half4 c1 [[color(1)]]; };\n"
	    "fragment M fc_mask(V i [[stage_in]]) { M m; m.c1 = half4(0, 0, 0.25, i.uv.x); return m; }\n"
	    "struct M2 { half4 c0 [[color(0)]]; half4 c1 [[color(1)]]; };\n"
	    "fragment M2 fc_mask2(V i [[stage_in]])\n"
	    "{ M2 m; m.c0 = half4(0, 0.5, 0, 1); m.c1 = half4(0, 0, 0.25, i.uv.x); return m; }\n"
	    "fragment half4 fc_read(V i [[stage_in]], half4 d0 [[color(0)]], half4 d1 [[color(1)]])\n"
	    "{ return half4(d1.a, d0.g, d1.b, 1); }\n"
	    "struct R { half4 c0 [[color(0)]]; half4 c1 [[color(1)]]; };\n"
	    "fragment R fc_read2(V i [[stage_in]], half4 d0 [[color(0)]], half4 d1 [[color(1)]])\n"
	    "{ R r; r.c0 = half4(d1.a, d0.g, d1.b, 1); r.c1 = d1; return r; }\n";
	NSError *err = nil;
	id<MTLLibrary> lib = [dev newLibraryWithSource: src options: nil error: &err];
	expect(lib != nil, [NSString stringWithFormat: @"fetch color 1: newLibraryWithSource (%@)",
	    err ? err.localizedDescription : @"no error"]);
	if (!lib)
		return;
	id<MTLRenderPipelineState> pso[4];
	NSString *const fs[4] = { @"fc_mask", @"fc_read", @"fc_read2", @"fc_mask2" };
	for (unsigned k = 0; k < 4; k++) {
		MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
		d.vertexFunction = [lib newFunctionWithName: @"fc_vs"];
		d.fragmentFunction = [lib newFunctionWithName: fs[k]];
		d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
		d.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
		err = nil;
		pso[k] = [dev newRenderPipelineStateWithDescriptor: d error: &err];
		expect(pso[k] != nil, [NSString stringWithFormat: @"fetch color 1: %@ pipeline (%@)",
		    fs[k], err ? err.localizedDescription : @"no error"]);
		if (!pso[k])
			return;
	}
	/* writer and reader as CoreAnimation's (the writer writes target 1
	 * alone, the reader target 0 alone), then a reader that writes target 1
	 * back too, and a writer of both targets with either reader */
	static const unsigned sizes[][4] = { { S, S, 0, 1 }, { 2880, 60, 0, 1 },
	    { 2880, 60, 0, 2 }, { 2880, 60, 3, 1 }, { 2880, 60, 3, 2 } };
	for (unsigned z = 0; z < 5; z++) {
		const unsigned W = sizes[z][0], H = sizes[z][1];
		const unsigned writer = sizes[z][2], reader = sizes[z][3];
		MTLTextureDescriptor *td = [MTLTextureDescriptor
		    texture2DDescriptorWithPixelFormat: MTLPixelFormatBGRA8Unorm width: W height: H
		    mipmapped: NO];
		td.usage = MTLTextureUsageRenderTarget;
		td.storageMode = MTLStorageModeShared;
		id<MTLTexture> c0 = [dev newTextureWithDescriptor: td];
		td.pixelFormat = MTLPixelFormatRGBA16Float;
		td.storageMode = MTLStorageModePrivate;
		id<MTLTexture> c1 = [dev newTextureWithDescriptor: td];
		id<MTLCommandQueue> queue = [dev newCommandQueue];
		/* the race is intermittent: repeat, and count the bad runs */
		unsigned bad = 0, badruns = 0, x0 = W, y0 = H, x1 = 0, y1 = 0;
		bool done = true;
		for (unsigned rep = 0; rep < 16; rep++) {
		const unsigned before = bad;
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
		rp.colorAttachments[0].texture = c0;
		rp.colorAttachments[0].loadAction = MTLLoadActionClear;
		rp.colorAttachments[0].storeAction = MTLStoreActionStore;
		rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0.5, 0, 1);
		rp.colorAttachments[1].texture = c1;
		rp.colorAttachments[1].loadAction = MTLLoadActionDontCare;
		rp.colorAttachments[1].storeAction = MTLStoreActionDontCare;
		id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor: rp];
		for (unsigned k = 0; k < 2; k++) {
			[enc setRenderPipelineState: pso[k == 0 ? writer : reader]];
			[enc drawPrimitives: MTLPrimitiveTypeTriangle vertexStart: 0 vertexCount: 3];
		}
		[enc endEncoding];
		[cb commit];
		[cb waitUntilCompleted];
		uint32_t *got = malloc((size_t)W * H * 4);
		[c0 getBytes: got bytesPerRow: W * 4 fromRegion: MTLRegionMake2D(0, 0, W, H)
		    mipmapLevel: 0];
		done = done && cb.status == MTLCommandBufferStatusCompleted;
		for (unsigned y = 0; cb.status == MTLCommandBufferStatusCompleted && y < H; y++)
			for (unsigned x = 0; x < W; x++) {
				const uint32_t v = got[y * W + x];
				/* BGRA in memory: b, g, r, a from the low byte */
				const int b = v & 255, g = (v >> 8) & 255, r = (v >> 16) & 255;
				const int wr = (int)lrint((x + 0.5) / W * 255);
				if (abs(r - wr) > 2 || abs(g - 128) > 2 || abs(b - 64) > 2) {
					x0 = MIN(x0, x);
					y0 = MIN(y0, y);
					x1 = MAX(x1, x);
					y1 = MAX(y1, y);
					if (bad++ < 3)
						printf("  %ux%u pixel %u,%u = r %d g %d b %d, expected %d 128 64\n",
						    W, H, x, y, r, g, b, wr);
				}
			}
		free(got);
		badruns += bad != before;
		}
		expect(done && bad == 0, [NSString
		    stringWithFormat: @"fetch color 1 (RGBA16Float, DontCare) after a draw of "
		    "another pipeline, %ux%u, %@ then %@: %u of 16 runs wrong, %u pixels "
		    "(in %u,%u-%u,%u)", W, H, fs[writer], fs[reader], badruns, bad, x0, y0, x1, y1]);
	}
}

/*
 * RenderBox's shapes (text drawn as outlines): target 0 is the picture,
 * target 1 an RG16Float scratch whose green channel gathers a shape's mask.
 * For each shape a draw blends the mask in (max, green alone, target 0
 * masked off), and one of another pipeline reads it by framebuffer fetch,
 * adds to the picture and sets the mask back to 0.  With a BGRA8 picture
 * the calendar widget was right; with an RGBA16Float one (its glass look)
 * digits had pieces missing, others at each drawing.  Each of 16 shapes
 * covers the target and adds 8/255.
 */
static void
fetchMask(id<MTLDevice> dev)
{
	NSString *src =
	    @"#include <metal_stdlib>\n"
	    "using namespace metal;\n"
	    "struct V { float4 p [[position]]; };\n"
	    "vertex V fm_vs(uint vid [[vertex_id]])\n"
	    "{ float2 q = float2((vid << 1) & 2, vid & 2);\n"
	    "  V o; o.p = float4(q * 2.0 - 1.0, 0, 1); return o; }\n"
	    "struct M { half4 c1 [[color(1)]]; };\n"
	    "fragment M fm_mask(V i [[stage_in]]) { M m; m.c1 = half4(0, 1, 0, 0); return m; }\n"
	    "struct R { half4 c0 [[color(0)]]; half4 c1 [[color(1)]]; };\n"
	    "fragment R fm_draw(V i [[stage_in]], half4 d1 [[color(1)]])\n"
	    "{ R r; r.c0 = half4(d1.g * (8.0h / 255.0h)); r.c1 = half4(0); return r; }\n";
	static const struct { MTLPixelFormat c0, c1; unsigned w, h; bool stencil; } t[] = {
		{ MTLPixelFormatBGRA8Unorm, MTLPixelFormatRG16Float, 352, 352, false },
		{ MTLPixelFormatRGBA16Float, MTLPixelFormatRG16Float, 352, 352, false },
		{ MTLPixelFormatRGBA16Float, MTLPixelFormatRG16Float, 2880, 60, false },
		{ MTLPixelFormatRGBA16Float, MTLPixelFormatRGBA16Float, 352, 352, false },
		{ MTLPixelFormatBGRA8Unorm, MTLPixelFormatRG16Float, 352, 352, true },
		{ MTLPixelFormatRGBA16Float, MTLPixelFormatRG16Float, 352, 352, true },
		{ MTLPixelFormatRGBA16Float, MTLPixelFormatRG16Float, 2880, 60, true },
	};
	/* RenderBox's: the mask draw marks its pixels, the other draws where
	 * there is a mark and takes it away */
	id<MTLDepthStencilState> dss[2];
	for (unsigned k = 0; k < 2; k++) {
		MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new];
		MTLStencilDescriptor *sd = [MTLStencilDescriptor new];
		sd.stencilCompareFunction = k ? MTLCompareFunctionNotEqual : MTLCompareFunctionAlways;
		sd.depthStencilPassOperation = k ? MTLStencilOperationZero : MTLStencilOperationReplace;
		dd.frontFaceStencil = dd.backFaceStencil = sd;
		dss[k] = [dev newDepthStencilStateWithDescriptor: dd];
	}
	NSError *err = nil;
	id<MTLLibrary> lib = [dev newLibraryWithSource: src options: nil error: &err];
	expect(lib != nil, [NSString stringWithFormat: @"fetch mask: newLibraryWithSource (%@)",
	    err ? err.localizedDescription : @"no error"]);
	if (!lib)
		return;
	for (unsigned z = 0; z < sizeof(t) / sizeof(t[0]); z++) {
		const unsigned W = t[z].w, H = t[z].h;
		id<MTLRenderPipelineState> pso[2];
		for (unsigned k = 0; k < 2; k++) {
			MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
			MTLRenderPipelineColorAttachmentDescriptor *a = d.colorAttachments[k == 0];
			d.vertexFunction = [lib newFunctionWithName: @"fm_vs"];
			d.fragmentFunction = [lib newFunctionWithName: k ? @"fm_draw" : @"fm_mask"];
			d.colorAttachments[0].pixelFormat = t[z].c0;
			d.colorAttachments[1].pixelFormat = t[z].c1;
			d.colorAttachments[0].writeMask = k ? MTLColorWriteMaskAll : MTLColorWriteMaskNone;
			d.colorAttachments[1].writeMask = MTLColorWriteMaskGreen;
			a.blendingEnabled = YES;
			a.sourceRGBBlendFactor = a.destinationRGBBlendFactor = MTLBlendFactorOne;
			a.sourceAlphaBlendFactor = a.destinationAlphaBlendFactor = MTLBlendFactorOne;
			a.rgbBlendOperation = a.alphaBlendOperation =
			    k ? MTLBlendOperationAdd : MTLBlendOperationMax;
			d.stencilAttachmentPixelFormat = t[z].stencil ? MTLPixelFormatStencil8 :
			    MTLPixelFormatInvalid;
			err = nil;
			pso[k] = [dev newRenderPipelineStateWithDescriptor: d error: &err];
			expect(pso[k] != nil, [NSString stringWithFormat:
			    @"fetch mask: formats %u %u, pipeline %u (%@)", (unsigned)t[z].c0,
			    (unsigned)t[z].c1, k, err ? err.localizedDescription : @"no error"]);
			if (!pso[k])
				return;
		}
		MTLTextureDescriptor *td = [MTLTextureDescriptor
		    texture2DDescriptorWithPixelFormat: t[z].c0 width: W height: H mipmapped: NO];
		td.usage = MTLTextureUsageRenderTarget;
		td.storageMode = MTLStorageModeShared;
		id<MTLTexture> c0 = [dev newTextureWithDescriptor: td];
		td.pixelFormat = t[z].c1;
		td.storageMode = MTLStorageModePrivate;
		id<MTLTexture> c1 = [dev newTextureWithDescriptor: td];
		td.pixelFormat = MTLPixelFormatStencil8;
		id<MTLTexture> st = t[z].stencil ? [dev newTextureWithDescriptor: td] : nil;
		id<MTLCommandQueue> queue = [dev newCommandQueue];
		const bool half =t[z].c0 == MTLPixelFormatRGBA16Float;
		const unsigned bpp = half ? 8 : 4;
		uint8_t *got = malloc((size_t)W * H * bpp);
		unsigned bad = 0, badruns = 0;
		bool done = true;
		for (unsigned rep = 0; rep < 16; rep++) {
			const unsigned before = bad;
			id<MTLCommandBuffer> cb = [queue commandBuffer];
			MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
			rp.colorAttachments[0].texture = c0;
			rp.colorAttachments[0].loadAction = MTLLoadActionClear;
			rp.colorAttachments[0].storeAction = MTLStoreActionStore;
			rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
			rp.colorAttachments[1].texture = c1;
			rp.colorAttachments[1].loadAction = MTLLoadActionClear;
			rp.colorAttachments[1].storeAction = MTLStoreActionDontCare;
			rp.colorAttachments[1].clearColor = MTLClearColorMake(0, 0, 0, 0);
			if (st) {
				rp.stencilAttachment.texture = st;
				rp.stencilAttachment.loadAction = MTLLoadActionClear;
				rp.stencilAttachment.storeAction = MTLStoreActionDontCare;
				rp.stencilAttachment.clearStencil = 0;
			}
			id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor: rp];
			for (unsigned k = 0; k < 32; k++) {
				if (st) {
					[enc setDepthStencilState: dss[k & 1]];
					[enc setStencilReferenceValue: k & 1 ? 0 : 1];
				}
				[enc setRenderPipelineState: pso[k & 1]];
				[enc drawPrimitives: MTLPrimitiveTypeTriangle vertexStart: 0
				    vertexCount: 3 instanceCount: k & 1 ? 1 : 3];
			}
			[enc endEncoding];
			[cb commit];
			[cb waitUntilCompleted];
			done = done && cb.status == MTLCommandBufferStatusCompleted;
			[c0 getBytes: got bytesPerRow: W * bpp
			    fromRegion: MTLRegionMake2D(0, 0, W, H) mipmapLevel: 0];
			for (unsigned i = 0; i < W * H; i++) {
				const float v = half ? ((const __fp16 *)(got + i * 8))[0] * 255 :
				    got[i * 4 + 2];
				if (fabsf(v - 128) > 2 && bad++ < 3)
					printf("  pixel %u,%u: %.1f of 128\n", i % W, i / W, v);
			}
			badruns += bad != before;
		}
		free(got);
		expect(done && bad == 0, [NSString stringWithFormat:
		    @"fetch mask: formats %u %u, %ux%u%s: %u of 16 runs wrong, %u pixels",
		    (unsigned)t[z].c0, (unsigned)t[z].c1, W, H, st ? ", stencil" : "",
		    badruns, bad]);
	}
}

/*
 * fetchMask's pattern as a page of text: a small shape in each 24x22 cell,
 * its mask from two rectangles side by side by a shader that takes a while
 * (RenderBox's walks the outline), then one rectangle over both that draws
 * it (source over) where the stencil is marked.  Between shapes, every
 * third cell is drawn in one draw that doesn't touch target 1 (a glyph
 * alone, RenderBox's mask_color).
 */
static void
fetchGlyphs(id<MTLDevice> dev)
{
	NSString *src =
	    @"#include <metal_stdlib>\n"
	    "using namespace metal;\n"
	    "struct V { float4 p [[position]]; float mask_offset [[center_no_perspective]];\n"
	    "  float mask_size [[center_no_perspective]]; float mask_position [[center_no_perspective]]; };\n"
	    "struct U { uint cell, parts, cols; float w, h; uint over; };\n"
	    "vertex V fg_vs(uint vid [[vertex_id]], uint n [[instance_id]], constant U &u [[buffer(0)]])\n"
	    "{ float2 q = float2(vid & 1, vid >> 1);\n"
	    "  float2 o = float2(u.cell % u.cols, u.cell / u.cols) * float2(24, 22) + float2(1);\n"
	    "  float w = 22.0 / u.parts; if (u.over) w = 22; else o.x += w * n; o += q * float2(w, 20);\n"
	    "  if (u.parts == 0) o = q * float2(u.w, u.h);\n"
	    "  V v; v.mask_offset = (u.over ? 512 + u.cell * 2 + n : ((u.cell * 131 + n * 17) & 511)) * 16384;\n"
	    "  v.mask_size = 440; v.mask_position = q.x * w + 22 * (20 * q.y - 0.5);\n"
	    "  v.p = float4(o.x / u.w * 2 - 1, 1 - o.y / u.h * 2, u.parts ? (200 - u.cell) * 0x1p-32 : 0, 1);\n"
	    "  return v; }\n"
	    "static float slow(float2 p, constant uint &n) {\n"
	    "  float a = 0; for (uint i = 0; i < n; i++) a += sin(p.x * i) * cos(p.y + a);\n"
	    "  return a > 1e9 ? 0.0 : 1.0; }\n"
	    "struct M { float2 c1 [[color(1)]]; };\n"
	    "[[early_fragment_tests]] fragment M fg_mask(V i [[stage_in]], constant uint &n [[buffer(0)]],\n"
	    "    const device uchar *bytes [[buffer(1)]])\n"
	    "{ M m; float v = 0; float at = floor(i.mask_position);\n"
	    "  if (at >= 0 && at < i.mask_size)\n"
	    "    v = bytes[int(at) + int(i.mask_offset)] / 255.0 * slow(i.p.xy, n);\n"
	    "  m.c1 = float2(0, v); return m; }\n"
	    "struct R { half4 c0 [[color(0)]]; float2 c1 [[color(1)]]; };\n"
	    "fragment R fg_draw(V i [[stage_in]], float2 d1 [[color(1)]])\n"
	    "{ R r; r.c0 = half4(d1.y); r.c1 = float2(0); return r; }\n"
	    "struct O { half4 c0 [[color(0)]]; };\n"
	    "fragment O fg_one(V i [[stage_in]], constant uint &n [[buffer(0)]])\n"
	    "{ O o; o.c0 = half4(slow(i.p.xy, n)); return o; }\n"
	    /* writes target 1 too, which its pipeline masks off */
	    "fragment R fg_plane(V i [[stage_in]]) { R r; r.c0 = half4(0); r.c1 = float2(0); return r; }\n";
	/* load: target 0 is loaded, not cleared; plane: a solid draw that
	 * writes only target 0 covers all of it after the masks and before
	 * the draws that read them (RenderBox's order for a widget's text);
	 * parts: the rectangles of a mask; over: they all cover
	 * the whole cell, each with its own half of the shape */
	static const struct { MTLPixelFormat c0; uint32_t n; bool load, plane; uint32_t parts;
	    bool over; } t[] = {
		{ MTLPixelFormatBGRA8Unorm, 2000, false, true, 2 },
		{ MTLPixelFormatRGBA16Float, 2000, false, false, 2 },
		{ MTLPixelFormatRGBA16Float, 2000, false, true, 2 },
		{ MTLPixelFormatRGBA16Float, 200, true, true, 2 },
		{ MTLPixelFormatRGBA16Float, 1, false, false, 2, true },
		{ MTLPixelFormatRGBA16Float, 1, true, true, 2, true },
		{ MTLPixelFormatBGRA8Unorm, 1, false, false, 2, true },
		{ MTLPixelFormatBGRA8Unorm, 1, true, true, 2, true },
		{ MTLPixelFormatBGRA8Unorm, 40, false, false, 2 },
		{ MTLPixelFormatRGBA16Float, 1, false, false, 2 },
		{ MTLPixelFormatRGBA16Float, 40, false, false, 2 },
		{ MTLPixelFormatRGBA16Float, 200, false, false, 2 },
		{ MTLPixelFormatRGBA16Float, 1, false, false, 11 },
		{ MTLPixelFormatRGBA16Float, 1, true, false, 2 },
		{ MTLPixelFormatRGBA16Float, 1, false, true, 2 },
		{ MTLPixelFormatRGBA16Float, 1, true, true, 11 },
		{ MTLPixelFormatRGBA16Float, 40, true, true, 11 },
		{ MTLPixelFormatBGRA8Unorm, 1, true, true, 11 },
	};
	static NSString *const fs[4] = { @"fg_mask", @"fg_draw", @"fg_one", @"fg_plane" };
	const unsigned W = 288, H = 224, cols = W / 24, cells = cols * (H / 22);
	NSError *err = nil;
	id<MTLLibrary> lib = [dev newLibraryWithSource: src options: nil error: &err];
	expect(lib != nil, [NSString stringWithFormat: @"fetch glyphs: newLibraryWithSource (%@)",
	    err ? err.localizedDescription : @"no error"]);
	if (!lib)
		return;
	/* a mask marks its pixels; the draw takes the marks; a lone glyph: no test */
	id<MTLDepthStencilState> dss[3];
	for (unsigned k = 0; k < 3; k++) {
		MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new];
		MTLStencilDescriptor *sd = [MTLStencilDescriptor new];
		sd.stencilCompareFunction = k == 1 ? MTLCompareFunctionNotEqual : MTLCompareFunctionAlways;
		sd.depthStencilPassOperation = k == 0 ? MTLStencilOperationReplace :
		    k == 1 ? MTLStencilOperationZero : MTLStencilOperationKeep;
		dd.frontFaceStencil = dd.backFaceStencil = sd;
		dss[k] = [dev newDepthStencilStateWithDescriptor: dd];
	}
	/* the masks' bytes, each run's and each mask's far from the others:
	 * they come from memory, not from a cache */
	static const uint16_t ix[4] = { 0, 1, 2, 3 };
	id<MTLBuffer> strip = [dev newBufferWithBytes: ix length: sizeof(ix)
	    options: MTLResourceStorageModeShared];
	const size_t run = 1024 * 16384;
	id<MTLBuffer> bytes = [dev newBufferWithLength: 16 * run options: MTLResourceStorageModeShared];
	memset(bytes.contents, 255, 16 * run);
	for (unsigned r = 0; r < 16; r++)	/* the upper halves: over's */
		for (unsigned e = 0; e < 512; e++) {
			uint8_t *b = (uint8_t *)bytes.contents + r * run + (512 + e) * 16384;
			for (unsigned i = 0; i < 440; i++)
				b[i] = (i % 22 >= 11) == (e & 1) ? 255 : 0;
		}
	for (unsigned z = 0; z < sizeof(t) / sizeof(t[0]); z++) {
		id<MTLRenderPipelineState> pso[4];
		for (unsigned k = 0; k < 4; k++) {
			MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
			MTLRenderPipelineColorAttachmentDescriptor *a = d.colorAttachments[k == 0];
			d.vertexFunction = [lib newFunctionWithName: @"fg_vs"];
			d.fragmentFunction = [lib newFunctionWithName: fs[k]];
			/* MTLTEST_RB: a directory with RenderBox's own
			 * mask_accumulate and accumulator_color, as darwin-display-host's
			 * watch saves them */
			if (k <= 1 && getenv("MTLTEST_RB") != NULL &&
			    strchr(getenv("MTLTEST_RB_PARTS") ?: "md", "md"[k])) {
				NSString *name = [NSString stringWithFormat: @"%s%s",
				    k ? "fcba10ca" : "fja11pa",
				    t[z].c0 == MTLPixelFormatRGBA16Float ? "3dheja4" : "4feja4"];
				id<MTLLibrary> rb = [dev newLibraryWithURL: [NSURL fileURLWithPath:
				    [NSString stringWithFormat: @"%s/%@.metallib",
				    getenv("MTLTEST_RB"), name]] error: &err];
				d.fragmentFunction = [rb newFunctionWithName: name];
				printf("  %s: %s\n", name.UTF8String,
				    d.fragmentFunction ? "RenderBox's" : "not found");
			}
			d.colorAttachments[0].pixelFormat = t[z].c0;
			d.colorAttachments[1].pixelFormat = MTLPixelFormatRG16Float;
			d.colorAttachments[0].writeMask = k ? MTLColorWriteMaskAll : MTLColorWriteMaskNone;
			d.colorAttachments[1].writeMask = k >= 2 ? MTLColorWriteMaskNone :
			    MTLColorWriteMaskGreen;
			d.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
			a.blendingEnabled = k != 3;
			a.sourceRGBBlendFactor = a.sourceAlphaBlendFactor = MTLBlendFactorOne;
			a.destinationRGBBlendFactor = a.destinationAlphaBlendFactor =
			    k ? MTLBlendFactorOneMinusSourceAlpha : MTLBlendFactorOne;
			a.rgbBlendOperation = a.alphaBlendOperation =
			    k ? MTLBlendOperationAdd : MTLBlendOperationMax;
			err = nil;
			pso[k] = [dev newRenderPipelineStateWithDescriptor: d error: &err];
			if (!pso[k]) {
				expect(false, [NSString stringWithFormat: @"fetch glyphs: %@ (%@)",
				    fs[k], err.localizedDescription]);
				return;
			}
		}
		MTLTextureDescriptor *td = [MTLTextureDescriptor
		    texture2DDescriptorWithPixelFormat: t[z].c0 width: W height: H mipmapped: NO];
		td.usage = MTLTextureUsageRenderTarget;
		td.storageMode = MTLStorageModeShared;
		id<MTLTexture> c0 = [dev newTextureWithDescriptor: td];
		td.storageMode = MTLStorageModePrivate;
		td.pixelFormat = MTLPixelFormatRG16Float;
		id<MTLTexture> c1 = [dev newTextureWithDescriptor: td];
		td.pixelFormat = MTLPixelFormatStencil8;
		id<MTLTexture> st = [dev newTextureWithDescriptor: td];
		id<MTLCommandQueue> queue = [dev newCommandQueue];
		const bool half = t[z].c0 == MTLPixelFormatRGBA16Float;
		const unsigned bpp = half ? 8 : 4;
		uint8_t *got = malloc((size_t)W * H * bpp);
		unsigned bad = 0, badruns = 0;
		bool done = true;
		for (unsigned rep = 0; rep < 16; rep++) {
			const unsigned before = bad;
			id<MTLCommandBuffer> cb = [queue commandBuffer];
			MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
			memset(got, 0, (size_t)W * H * bpp);
			[c0 replaceRegion: MTLRegionMake2D(0, 0, W, H) mipmapLevel: 0
			    withBytes: got bytesPerRow: W * bpp];
			rp.colorAttachments[0].texture = c0;
			rp.colorAttachments[0].loadAction = t[z].load ? MTLLoadActionLoad :
			    MTLLoadActionClear;
			rp.colorAttachments[0].storeAction = MTLStoreActionStore;
			rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
			rp.colorAttachments[1].texture = c1;
			rp.colorAttachments[1].loadAction = MTLLoadActionClear;
			rp.colorAttachments[1].storeAction = MTLStoreActionDontCare;
			rp.colorAttachments[1].clearColor = MTLClearColorMake(0, 0, 0, 0);
			rp.stencilAttachment.texture = st;
			rp.stencilAttachment.loadAction = MTLLoadActionClear;
			rp.stencilAttachment.storeAction = MTLStoreActionDontCare;
			id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor: rp];
			/* n, and at 0x24 RenderBox's color */
			struct { uint32_t n, pad[8]; __fp16 color[4]; } fb =
			    { t[z].n, { 0 }, { 1, 1, 1, 1 } };
			[enc setFragmentBytes: &fb length: sizeof(fb) atIndex: 0];
			[enc setFragmentBuffer: bytes offset: rep * run atIndex: 1];
			[enc setFragmentBuffer: bytes offset: rep * run atIndex: 2];
			/* with a plane: all masks, the plane, the draws */
			for (unsigned i = 0; i < cells * (t[z].plane ? 2 : 1); i++) {
				const unsigned c = i % cells, last = c % 3 == 2 ? 2 : 1;
				unsigned first = c % 3 == 2 ? 2 : 0, end = last + 1;
				if (t[z].plane && i < cells)
					end = 1;
				else if (t[z].plane)
					first = last;
				if (t[z].plane && i == cells) {
					struct { uint32_t cell, parts, cols; float w, h; uint32_t over; } u =
					    { 0, 0, cols, W, H, 0 };
					[enc setRenderPipelineState: pso[3]];
					[enc setDepthStencilState: dss[2]];
					[enc setVertexBytes: &u length: sizeof(u) atIndex: 0];
					[enc drawPrimitives: MTLPrimitiveTypeTriangleStrip
					    vertexStart: 0 vertexCount: 4 instanceCount: 1];
				}
				for (unsigned k = first; k < end; k++) {
					struct { uint32_t cell, parts, cols; float w, h; uint32_t over; } u =
					    { c, k == 0 ? t[z].parts : 1, cols, W, H, t[z].over };
					[enc setRenderPipelineState: pso[k]];
					[enc setDepthStencilState: dss[k]];
					[enc setStencilReferenceValue: k == 0];
					[enc setVertexBytes: &u length: sizeof(u) atIndex: 0];
					[enc drawIndexedPrimitives: MTLPrimitiveTypeTriangleStrip
					    indexCount: 4 indexType: MTLIndexTypeUInt16
					    indexBuffer: strip indexBufferOffset: 0
					    instanceCount: u.parts];
				}
			}
			[enc endEncoding];
			[cb commit];
			[cb waitUntilCompleted];
			done = done && cb.status == MTLCommandBufferStatusCompleted;
			[c0 getBytes: got bytesPerRow: W * bpp
			    fromRegion: MTLRegionMake2D(0, 0, W, H) mipmapLevel: 0];
			for (unsigned y = 0; y < H; y++)
				for (unsigned x = 0; x < W; x++) {
					const unsigned i = y * W + x, cx = x % 24, cy = y % 22;
					const bool in = y / 22 < H / 22 && cx >= 1 && cx < 23 &&
					    cy >= 1 && cy < 21;
					const float v = half ? ((const __fp16 *)(got + i * 8))[0] :
					    got[i * 4 + 2] / 255.0f;
					if (fabsf(v - in) > 0.01f && bad++ < 3)
						printf("  pixel %u,%u (cell %u): %.2f, not %d\n",
						    x, y, y / 22 * cols + x / 24, v, in);
				}
			badruns += bad != before;
		}
		free(got);
		expect(done && bad == 0, [NSString stringWithFormat:
		    @"fetch glyphs: format %u, %u steps a pixel%s%s, masks of %u%s: %u of 16 runs wrong, %u pixels",
		    (unsigned)t[z].c0, t[z].n, t[z].load ? ", loaded" : "",
		    t[z].plane ? ", a plane between" : "", t[z].parts,
		    t[z].over ? " overlapping" : "", badruns, bad]);
	}
}

static void blurChainAt(id<MTLDevice>, id<MTLLibrary>, __strong id<MTLRenderPipelineState> *,
    unsigned, unsigned);

static void
blurChain(id<MTLDevice> dev)
{
	NSString *src =
	    @"#include <metal_stdlib>\n"
	    "using namespace metal;\n"
	    "struct V { float4 p [[position]]; float2 uv; };\n"
	    "vertex V bc_vs(uint vid [[vertex_id]])\n"
	    "{ float2 q = float2((vid << 1) & 2, vid & 2);\n"
	    "  V o; o.p = float4(q * 2.0 - 1.0, 0, 1); o.uv = float2(q.x, 1.0 - q.y); return o; }\n"
	    "fragment half4 bc_base(V i [[stage_in]])\n"
	    "{ return half4(i.uv.x, i.uv.y, (i.uv.x + i.uv.y) * 0.5, 0); }\n"
	    "fragment half4 bc_down(V i [[stage_in]], texture2d<half> t [[texture(0)]],\n"
	    "    constant float &lvl [[buffer(0)]])\n"
	    "{ constexpr sampler s(filter::linear, mip_filter::nearest, address::clamp_to_zero);\n"
	    "  half4 c = t.sample(s, i.uv, level(lvl)); c.a += 1.0h; return c; }\n"
	    "fragment half4 bc_read(V i [[stage_in]], texture2d<half> t [[texture(0)]])\n"
	    "{ constexpr sampler s(filter::linear, mip_filter::linear, address::clamp_to_edge);\n"
	    "  return t.sample(s, i.uv, level(2.5)); }\n"
	    "kernel void bc_q(texture2d<half> t [[texture(0)]], device uint *out [[buffer(0)]],\n"
	    "    uint id [[thread_position_in_grid]])\n"
	    "{ out[id] = id == 0 ? t.get_num_mip_levels() : id == 1 ? t.get_width(2) : t.get_height(3); }\n";
	NSError *err = nil;
	id<MTLLibrary> lib = [dev newLibraryWithSource: src options: nil error: &err];
	expect(lib != nil, [NSString stringWithFormat: @"blur chain: newLibraryWithSource (%@)",
	    err ? err.localizedDescription : @"no error"]);
	if (!lib)
		return;
	id<MTLRenderPipelineState> pso[3];
	NSString *const fs[3] = { @"bc_base", @"bc_down", @"bc_read" };
	for (unsigned k = 0; k < 3; k++) {
		MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
		d.vertexFunction = [lib newFunctionWithName: @"bc_vs"];
		d.fragmentFunction = [lib newFunctionWithName: fs[k]];
		d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
		err = nil;
		pso[k] = [dev newRenderPipelineStateWithDescriptor: d error: &err];
		expect(pso[k] != nil, [NSString stringWithFormat: @"blur chain: %@ pipeline (%@)",
		    fs[k], err ? err.localizedDescription : @"no error"]);
		if (!pso[k])
			return;
	}
	/* square, then menu-bar strips (2880 wide, as the guest's display; and
	 * a quarter of it): sizes that are not powers of two, levels that are
	 * not half the one above, textures larger than a page of tiles */
	static const unsigned sizes[][2] = { { S, S }, { 2880, 74 }, { 720, 37 }, { 1470, 148 } };
	for (unsigned k = 0; k < sizeof(sizes) / sizeof(sizes[0]); k++)
		blurChainAt(dev, lib, pso, sizes[k][0], sizes[k][1]);
}

static void
blurChainAt(id<MTLDevice> dev, id<MTLLibrary> lib, __strong id<MTLRenderPipelineState> *pso,
    unsigned W, unsigned H)
{
	MTLTextureDescriptor *td = [MTLTextureDescriptor
	    texture2DDescriptorWithPixelFormat: MTLPixelFormatRGBA16Float width: W height: H
	    mipmapped: YES];
	td.mipmapLevelCount = 4;
	td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
	td.storageMode = MTLStorageModePrivate;
	id<MTLTexture> t = [dev newTextureWithDescriptor: td];
	td.mipmapLevelCount = 1;
	id<MTLTexture> out = [dev newTextureWithDescriptor: td];
	expect(t != nil && out != nil, [NSString stringWithFormat:
	    @"blur chain %ux%u: RGBA16Float targets", W, H]);
	if (!t || !out)
		return;
	unsigned w[5], h[5], at[6];
	at[0] = 0;
	for (unsigned l = 0; l < 5; l++) {
		w[l] = l < 4 ? MAX(W >> l, 1u) : W;
		h[l] = l < 4 ? MAX(H >> l, 1u) : H;
		at[l + 1] = at[l] + w[l] * h[l];
	}

	id<MTLCommandQueue> queue = [dev newCommandQueue];
	id<MTLCommandBuffer> cb = [queue commandBuffer];
	for (unsigned level = 0; level < 5; level++) {
		MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
		rp.colorAttachments[0].texture = level < 4 ? t : out;
		rp.colorAttachments[0].level = level < 4 ? level : 0;
		rp.colorAttachments[0].loadAction = MTLLoadActionClear;
		rp.colorAttachments[0].storeAction = MTLStoreActionStore;
		rp.colorAttachments[0].clearColor = MTLClearColorMake(1, 0, 1, 9);
		id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor: rp];
		[enc setRenderPipelineState: pso[level == 0 ? 0 : level < 4 ? 1 : 2]];
		if (level > 0) {
			const float from = level - 1;
			[enc setFragmentTexture: t atIndex: 0];
			[enc setFragmentBytes: &from length: sizeof(from) atIndex: 0];
		}
		[enc drawPrimitives: MTLPrimitiveTypeTriangle vertexStart: 0 vertexCount: 3];
		[enc endEncoding];
	}
	/* levels 0-3 of the chain, then the LOD 2.5 read, 8 bytes a texel */
	id<MTLBuffer> rb = [dev newBufferWithLength: at[5] * 8 options: MTLResourceStorageModeShared];
	id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
	for (unsigned level = 0; level < 5; level++) {
		[be copyFromTexture: level < 4 ? t : out sourceSlice: 0
		    sourceLevel: level < 4 ? level : 0
		    sourceOrigin: MTLOriginMake(0, 0, 0) sourceSize: MTLSizeMake(w[level], h[level], 1)
		    toBuffer: rb destinationOffset: at[level] * 8
		    destinationBytesPerRow: w[level] * 8 destinationBytesPerImage: w[level] * h[level] * 8];
	}
	[be endEncoding];
	[cb commit];
	[cb waitUntilCompleted];
	BOOL done = cb.status == MTLCommandBufferStatusCompleted;

	unsigned bad[5] = { 0, 0, 0, 0, 0 };
	for (unsigned level = 0; done && level < 5; level++) {
		const unsigned n = w[level], m = h[level];
		const __fp16 *p = (const __fp16 *)rb.contents + at[level] * 4;
		for (unsigned y = 0; y < m; y++)
			for (unsigned x = 0; x < n; x++) {
				const double u = (x + 0.5) / n, v = (y + 0.5) / m;
				const double want[4] = { u, v, (u + v) / 2, level < 4 ? level : 2.5 };
				/* the LOD 2.5 read: only where level 3's texels surround */
				if (level == 4 && (u < 0.5 / w[3] || v < 0.5 / h[3] ||
				    u > 1 - 0.5 / w[3] || v > 1 - 0.5 / h[3]))
					continue;
				const __fp16 *g = p + (y * n + x) * 4;
				for (unsigned c = 0; c < 4; c++)
					if (fabs((double)g[c] - want[c]) > 0.004) {
						if (bad[level]++ < 3)
							printf("  %ux%u %s %u texel %u,%u = %.4f %.4f %.4f %.4f,"
							    " expected %.4f %.4f %.4f %.4f\n", W, H,
							    level < 4 ? "level" : "lod 2.5 read", level < 4 ? level : 0,
							    x, y, (double)g[0], (double)g[1], (double)g[2], (double)g[3],
							    want[0], want[1], want[2], want[3]);
						break;
					}
			}
	}
	expect(done && bad[0] + bad[1] + bad[2] + bad[3] == 0, [NSString stringWithFormat:
	    @"blur chain %ux%u: levels 0-3 drawn from the level above: %u, %u, %u, %u texels wrong"
	    " (status %ld)", W, H, bad[0], bad[1], bad[2], bad[3], (long)cb.status]);
	expect(done && bad[4] == 0, [NSString stringWithFormat:
	    @"blur chain %ux%u: read at level(2.5): %u texels wrong", W, H, bad[4]]);

	id<MTLBuffer> q = [dev newBufferWithLength: N * 4 options: MTLResourceStorageModeShared];
	done = dispatch(dev, lib, @"bc_q", ^(id<MTLComputeCommandEncoder> e) {
		[e setTexture: t atIndex: 0];
		[e setBuffer: q offset: 0 atIndex: 0];
	});
	const uint32_t *qv = q.contents;
	expect(done && qv[0] == 4 && qv[1] == w[2] && qv[2] == h[3], [NSString stringWithFormat:
	    @"blur chain %ux%u: levels %u (4), width(2) %u (%u), height(3) %u (%u)",
	    W, H, qv[0], qv[1], w[2], qv[2], h[3]]);
}

/* texture types other than 2D (WoW makes 3D and cube textures): a kernel
 * per type samples (or reads) texel i into out[i], from source through
 * Apple's compiler. 1D: 16 texels 2i+1. 3D: 4x4x4, two levels, level 0
 * 100+i (uploaded by a blit with bytesPerImage), level 1 1000+i
 * (replaceRegion with bytesPerImage), read back whole with getBytes; its
 * depth, level count and level-1 width queried. Cube: 4x4 faces, face f
 * all 10f+1, sampled at each face's direction; cube array of 2: cube a
 * face f 10(6a+f)+1. */
static void
textypes(id<MTLDevice> dev)
{
	NSString *src =
	    @"#include <metal_stdlib>\n"
	    "using namespace metal;\n"
	    "kernel void tt_1d(texture1d<float> t [[texture(0)]], sampler s [[sampler(0)]],\n"
	    "    device float *out [[buffer(0)]], uint id [[thread_position_in_grid]])\n"
	    "{ out[id] = t.sample(s, (float(id % 16) + 0.5) / 16.0).x; }\n"
	    "kernel void tt_cs(texture1d<float> t [[texture(0)]], sampler s [[sampler(0)]],\n"
	    "    device float *out [[buffer(0)]], uint id [[thread_position_in_grid]])\n"
	    "{ constexpr sampler cs(filter::linear, address::clamp_to_edge);\n"
	    "  out[id] = t.sample(cs, float(id % 16) / 16.0).x + 1000.0 * t.sample(s, 0.5 / 16.0).x; }\n"
	    "static float3 c3(uint i, float n) { return (float3(i % 4, (i / 4) % 4, i / 16) + 0.5) / n; }\n"
	    "kernel void tt_3d(texture3d<float> t [[texture(0)]], sampler s [[sampler(0)]],\n"
	    "    device float *out [[buffer(0)]], uint id [[thread_position_in_grid]])\n"
	    "{ uint i = id % 64; out[id] = t.sample(s, c3(i, 4.0), level(0)).x; }\n"
	    "kernel void tt_3d_l1(texture3d<float> t [[texture(0)]], sampler s [[sampler(0)]],\n"
	    "    device float *out [[buffer(0)]], uint id [[thread_position_in_grid]])\n"
	    "{ uint i = id % 8; out[id] = t.sample(s, (float3(i % 2, (i / 2) % 2, i / 4) + 0.5) / 2.0, level(1)).x; }\n"
	    "kernel void tt_3d_read(texture3d<float, access::read> t [[texture(0)]],\n"
	    "    device float *out [[buffer(0)]], uint id [[thread_position_in_grid]])\n"
	    "{ uint i = id % 64; out[id] = t.read(uint3(i % 4, (i / 4) % 4, i / 16)).x; }\n"
	    "kernel void tt_3d_q(texture3d<float> t [[texture(0)]],\n"
	    "    device float *out [[buffer(0)]], uint id [[thread_position_in_grid]])\n"
	    "{ out[id] = id == 0 ? t.get_depth() : id == 1 ? t.get_num_mip_levels() : t.get_width(1); }\n"
	    "constant float3 dirs[6] = { float3(1,0,0), float3(-1,0,0), float3(0,1,0),\n"
	    "    float3(0,-1,0), float3(0,0,1), float3(0,0,-1) };\n"
	    "kernel void tt_cube(texturecube<float> t [[texture(0)]], sampler s [[sampler(0)]],\n"
	    "    device float *out [[buffer(0)]], uint id [[thread_position_in_grid]])\n"
	    "{ out[id] = t.sample(s, dirs[id % 6]).x; }\n"
	    "kernel void tt_cube_array(texturecube_array<float> t [[texture(0)]], sampler s [[sampler(0)]],\n"
	    "    device float *out [[buffer(0)]], uint id [[thread_position_in_grid]])\n"
	    "{ out[id] = t.sample(s, dirs[id % 6], (id / 6) % 2).x; }\n"
	    "kernel void tt_w3d(texture3d<float, access::write> t [[texture(0)]],\n"
	    "    uint id [[thread_position_in_grid]])\n"
	    "{ t.write(float4(id + 1), uint3(id % 8, (id / 8) % 4, id / 32)); }\n"
	    "kernel void tt_warray(texture2d_array<float, access::write> t [[texture(0)]],\n"
	    "    uint id [[thread_position_in_grid]])\n"
	    "{ t.write(float4(id + 1), uint2(id % 8, (id / 8) % 4), id / 32); }\n"
	    "kernel void tt_wcube(texturecube<float, access::write> t [[texture(0)]],\n"
	    "    uint id [[thread_position_in_grid]])\n"
	    "{ if (id < 96) t.write(float4(id + 1), uint2(id % 4, (id / 4) % 4), id / 16); }\n"
	    "kernel void tt_v2d(texture2d<float> t [[texture(0)]],\n"
	    "    device float *out [[buffer(0)]], uint id [[thread_position_in_grid]])\n"
	    "{ out[id] = t.read(uint2(id % 8, (id / 8) % 4)).x; }\n"
	    "kernel void tt_vmip(texture2d<float> t [[texture(0)]],\n"
	    "    device float *out [[buffer(0)]], uint id [[thread_position_in_grid]])\n"
	    "{ out[id] = t.read(uint2(id % 4, (id / 4) % 4)).x + 1000 * t.get_num_mip_levels() + 100000 * t.get_width(); }\n"
	    "kernel void tt_wv2d(texture2d<float, access::write> t [[texture(0)]],\n"
	    "    uint id [[thread_position_in_grid]])\n"
	    "{ if (id < 32) t.write(float4(7000 + id), uint2(id % 8, id / 8)); }\n"
	    "kernel void tt_wh(texture2d<half, access::write> t [[texture(0)]],\n"
	    "    uint id [[thread_position_in_grid]])\n"
	    "{ half v = half(id) / 32.0h; t.write(half4(v, 1.0h - v, 0.5h, 0.25h), uint2(id % 8, id / 8)); }\n"
	    "kernel void tt_wsrgb(texture2d<float, access::write> t [[texture(0)]],\n"
	    "    uint id [[thread_position_in_grid]])\n"
	    "{ float v = float(id) / 31.0; t.write(float4(v, v, v, 1.0), uint2(id % 8, id / 8)); }\n"
	    "kernel void tt_wu16(texture2d<ushort, access::write> t [[texture(0)]],\n"
	    "    uint id [[thread_position_in_grid]])\n"
	    "{ ushort u = ushort(id); t.write(ushort4(u + 1, u + 100, u + 1000, u + 30000), uint2(id % 8, id / 8)); }\n"
	    "kernel void tt_bc(texture2d<float> t [[texture(0)]],\n"
	    "    device float *out [[buffer(0)]], uint id [[thread_position_in_grid]])\n"
	    "{ float4 c = t.read(uint2(id % 8, (id / 8) % 8)); out[id] = dot(c, float4(1, 2, 4, 8)); }\n";
	NSError *err = nil;
	id<MTLLibrary> lib = [dev newLibraryWithSource: src options: nil error: &err];
	expect(lib != nil, [NSString stringWithFormat: @"texture types: newLibraryWithSource (%@)",
	    err ? err.localizedDescription : @"no error"]);
	if (!lib)
		return;

	MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
	sd.minFilter = MTLSamplerMinMagFilterNearest;
	sd.magFilter = MTLSamplerMinMagFilterNearest;
	sd.mipFilter = MTLSamplerMipFilterNearest;
	id<MTLSamplerState> ss = [dev newSamplerStateWithDescriptor: sd];
	id<MTLBuffer> outb = [dev newBufferWithLength: N * 4 options: MTLResourceStorageModeShared];
	const float *out = outb.contents;
	/* KERNEL on T, out[i] against WANT(i) */
	void (^probe)(NSString *, id<MTLTexture>, float (^)(unsigned)) =
	    ^(NSString *kernel, id<MTLTexture> t, float (^want)(unsigned)) {
		memset(outb.contents, 0xa5, N * 4);
		BOOL done = t && ss && dispatch(dev, lib, kernel, ^(id<MTLComputeCommandEncoder> e) {
			[e setTexture: t atIndex: 0];
			[e setSamplerState: ss atIndex: 0];
			[e setBuffer: outb offset: 0 atIndex: 0];
		});
		unsigned bad = 0;
		for (unsigned i = 0; done && i < N; i++) {
			if (out[i] != want(i) && bad++ < 4)
				printf("  out[%u] = %g, expected %g\n", i, out[i], want(i));
		}
		expect(done && bad == 0, [NSString stringWithFormat: @"%@: %u of %u right", kernel,
		    done ? N - bad : 0, N]);
	};

	MTLTextureDescriptor *td = [MTLTextureDescriptor new];
	td.pixelFormat = MTLPixelFormatR32Float;
	td.usage = MTLTextureUsageShaderRead;
	td.storageMode = MTLStorageModeShared;

	td.textureType = MTLTextureType1D;
	td.width = 16;
	id<MTLTexture> t1 = [dev newTextureWithDescriptor: td];
	expect(t1 != nil, @"newTextureWithDescriptor 1D");
	float v[128];
	for (unsigned i = 0; i < 16; i++)
		v[i] = 2 * i + 1;
	[t1 replaceRegion: MTLRegionMake1D(0, 16) mipmapLevel: 0 withBytes: v bytesPerRow: 64];
	probe(@"tt_1d", t1, ^float (unsigned i) { return 2 * (i % 16) + 1; });

	/* a constexpr sampler (linear, the slot after the API's nearest one):
	 * at the edge between texels i-1 and i their mean, 2i (texel 0 alone
	 * at 0, clamped), plus 1000 times texel 0 through the API's sampler.
	 * R16Float: filterable everywhere, and the means are exact in it.
	 * Unbound, the slot sampled nearest: 2i+1. */
	{
		MTLTextureDescriptor *hd = [MTLTextureDescriptor new];
		hd.textureType = MTLTextureType1D;
		hd.pixelFormat = MTLPixelFormatR16Float;
		hd.width = 16;
		hd.usage = MTLTextureUsageShaderRead;
		hd.storageMode = MTLStorageModeShared;
		id<MTLTexture> th = [dev newTextureWithDescriptor: hd];
		__fp16 hv[16];
		for (unsigned i = 0; i < 16; i++)
			hv[i] = 2 * i + 1;
		[th replaceRegion: MTLRegionMake1D(0, 16) mipmapLevel: 0 withBytes: hv bytesPerRow: 32];
		probe(@"tt_cs", th, ^float (unsigned i) {
			return (i % 16 == 0 ? 1 : 2 * (i % 16)) + 1000;
		});
	}

	td.textureType = MTLTextureType3D;
	td.width = td.height = td.depth = 4;
	td.mipmapLevelCount = 2;
	id<MTLTexture> t3 = [dev newTextureWithDescriptor: td];
	expect(t3 != nil, @"newTextureWithDescriptor 3D, 2 levels");
	for (unsigned i = 0; i < 64; i++)
		v[i] = 100 + i;
	/* level 0 by a blit: planes 80 bytes apart (a 16-byte gap after each
	 * 64-byte plane), rows 16 */
	id<MTLBuffer> staging = [dev newBufferWithLength: 4 * 80 options: MTLResourceStorageModeShared];
	for (unsigned z = 0; z < 4; z++)
		memcpy((uint8_t *)staging.contents + z * 80, v + z * 16, 64);
	id<MTLCommandQueue> queue = [dev newCommandQueue];
	id<MTLCommandBuffer> cb = [queue commandBuffer];
	id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
	if (t3)
		[blit copyFromBuffer: staging sourceOffset: 0 sourceBytesPerRow: 16 sourceBytesPerImage: 80
		    sourceSize: MTLSizeMake(4, 4, 4) toTexture: t3 destinationSlice: 0
		    destinationLevel: 0 destinationOrigin: MTLOriginMake(0, 0, 0)];
	[blit endEncoding];
	[cb commit];
	[cb waitUntilCompleted];
	expect(cb.status == MTLCommandBufferStatusCompleted, @"3D: blit copyFromBuffer with bytesPerImage");
	float l1[8];
	for (unsigned i = 0; i < 8; i++)
		l1[i] = 1000 + i;
	[t3 replaceRegion: MTLRegionMake3D(0, 0, 0, 2, 2, 2) mipmapLevel: 1 slice: 0 withBytes: l1
	    bytesPerRow: 8 bytesPerImage: 16];
	float back[64];
	memset(back, 0, sizeof(back));
	[t3 getBytes: back bytesPerRow: 16 bytesPerImage: 64 fromRegion: MTLRegionMake3D(0, 0, 0, 4, 4, 4)
	    mipmapLevel: 0 slice: 0];
	unsigned bad = 0;
	for (unsigned i = 0; i < 64; i++)
		bad += back[i] != 100 + i;
	expect(t3 && bad == 0, [NSString stringWithFormat: @"3D: getBytes of the whole level, %u of 64 right",
	    64 - bad]);
	probe(@"tt_3d", t3, ^float (unsigned i) { return 100 + i % 64; });
	probe(@"tt_3d_l1", t3, ^float (unsigned i) { return 1000 + i % 8; });
	probe(@"tt_3d_read", t3, ^float (unsigned i) { return 100 + i % 64; });
	probe(@"tt_3d_q", t3, ^float (unsigned i) { return i == 0 ? 4 : i == 1 ? 2 : 2; });

	td.textureType = MTLTextureTypeCube;
	td.width = td.height = 4;
	td.depth = 1;
	td.mipmapLevelCount = 1;
	id<MTLTexture> tc = [dev newTextureWithDescriptor: td];
	expect(tc != nil, @"newTextureWithDescriptor cube");
	for (unsigned f = 0; f < 6; f++) {
		for (unsigned i = 0; i < 16; i++)
			v[i] = 10 * f + 1;
		[tc replaceRegion: MTLRegionMake2D(0, 0, 4, 4) mipmapLevel: 0 slice: f withBytes: v
		    bytesPerRow: 16 bytesPerImage: 64];
	}
	probe(@"tt_cube", tc, ^float (unsigned i) { return 10 * (i % 6) + 1; });

	td.textureType = MTLTextureTypeCubeArray;
	td.arrayLength = 2;
	id<MTLTexture> tca = [dev newTextureWithDescriptor: td];
	expect(tca != nil, @"newTextureWithDescriptor cube array of 2");
	for (unsigned s = 0; s < 12; s++) {
		for (unsigned i = 0; i < 16; i++)
			v[i] = 10 * s + 1;
		[tca replaceRegion: MTLRegionMake2D(0, 0, 4, 4) mipmapLevel: 0 slice: s withBytes: v
		    bytesPerRow: 16 bytesPerImage: 64];
	}
	probe(@"tt_cube_array", tca, ^float (unsigned i) { return 10 * (6 * ((i / 6) % 2) + i % 6) + 1; });

	/* shader writes to layered and 3D textures (WoW's volumes): texel i of
	 * an 8x4x8 3D texture, an 8x4 array of 8 layers and a cube of 4x4 faces
	 * gets i + 1, read back with getBytes */
	MTLTextureDescriptor *wd = [MTLTextureDescriptor new];
	wd.pixelFormat = MTLPixelFormatR32Float;
	wd.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
	wd.storageMode = MTLStorageModeShared;
	const MTLTextureType wtypes[3] = {MTLTextureType3D, MTLTextureType2DArray, MTLTextureTypeCube};
	NSString *wkernels[3] = {@"tt_w3d", @"tt_warray", @"tt_wcube"};
	for (unsigned k = 0; k < 3; k++) {
		wd.textureType = wtypes[k];
		wd.width = k == 2 ? 4 : 8;
		wd.height = 4;
		wd.depth = k == 0 ? 8 : 1;
		wd.arrayLength = k == 1 ? 8 : 1;
		id<MTLTexture> wt = [dev newTextureWithDescriptor: wd];
		expect(wt != nil, [NSString stringWithFormat: @"%@: writable texture", wkernels[k]]);
		if (!wt)
			continue;
		const unsigned planes = k == 2 ? 6 : 8, plane = wd.width * 4;
		float zero[256];
		memset(zero, 0, sizeof(zero));
		for (unsigned p = 0; p < planes; p++) {
			if (k == 0)
				[wt replaceRegion: MTLRegionMake3D(0, 0, p, 8, 4, 1) mipmapLevel: 0 slice: 0
				    withBytes: zero bytesPerRow: 32 bytesPerImage: 128];
			else
				[wt replaceRegion: MTLRegionMake2D(0, 0, wd.width, 4) mipmapLevel: 0 slice: p
				    withBytes: zero bytesPerRow: wd.width * 4 bytesPerImage: plane * 4];
		}
		BOOL done = dispatch(dev, lib, wkernels[k], ^(id<MTLComputeCommandEncoder> e) {
			[e setTexture: wt atIndex: 0];
		});
		float got[256];
		memset(got, 0, sizeof(got));
		for (unsigned p = 0; p < planes; p++) {
			if (k == 0)
				[wt getBytes: got + p * plane bytesPerRow: 32 bytesPerImage: 128
				    fromRegion: MTLRegionMake3D(0, 0, p, 8, 4, 1) mipmapLevel: 0 slice: 0];
			else
				[wt getBytes: got + p * plane bytesPerRow: wd.width * 4 bytesPerImage: plane * 4
				    fromRegion: MTLRegionMake2D(0, 0, wd.width, 4) mipmapLevel: 0 slice: p];
		}
		unsigned wbad = 0;
		for (unsigned i = 0; i < planes * plane; i++) {
			if (got[i] != i + 1 && wbad++ < 4)
				printf("  %s texel %u = %g, expected %u\n", wkernels[k].UTF8String, i, got[i], i + 1);
		}
		expect(done && wbad == 0, [NSString stringWithFormat: @"%@: %u of %u texels written right",
		    wkernels[k], planes * plane - wbad, planes * plane]);
	}

	/* shader writes of 16-bit data (half4, ushort4: Core Image's and
	 * VideoToolbox's kernels; the M5 stages them packed, imgwci f71 1):
	 * an 8x4 texture, texel i gets (i/32, 1 - i/32, 0.5, 0.25) as half to
	 * RGBA16Float and to RGBA8Unorm, and (i+1, i+100, i+1000, i+30000) as
	 * ushort to RGBA16Uint, all four channels read back */
	const MTLPixelFormat hfmts[3] = {MTLPixelFormatRGBA16Float, MTLPixelFormatRGBA8Unorm,
	    MTLPixelFormatRGBA16Uint};
	NSString *hkernels[3] = {@"tt_wh", @"tt_wh", @"tt_wu16"};
	const char *hnames[3] = {"RGBA16Float", "RGBA8Unorm", "RGBA16Uint"};
	for (unsigned k = 0; k < 3; k++) {
		MTLTextureDescriptor *hd = [MTLTextureDescriptor
		    texture2DDescriptorWithPixelFormat: hfmts[k] width: 8 height: 4 mipmapped: NO];
		hd.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
		hd.storageMode = MTLStorageModeShared;
		id<MTLTexture> ht = [dev newTextureWithDescriptor: hd];
		const unsigned bpp = k == 1 ? 4 : 8;
		uint8_t hb[8 * 4 * 8];
		memset(hb, 0, sizeof(hb));
		[ht replaceRegion: MTLRegionMake2D(0, 0, 8, 4) mipmapLevel: 0 withBytes: hb
		    bytesPerRow: 8 * bpp];
		BOOL done = ht != nil && dispatch(dev, lib, hkernels[k], ^(id<MTLComputeCommandEncoder> e) {
			[e setTexture: ht atIndex: 0];
		});
		memset(hb, 0xee, sizeof(hb));
		[ht getBytes: hb bytesPerRow: 8 * bpp fromRegion: MTLRegionMake2D(0, 0, 8, 4)
		    mipmapLevel: 0];
		unsigned hbad = 0;
		for (unsigned i = 0; i < 32; i++) {
			float want[4], have[4];
			float v = i / 32.0f;

			for (unsigned c = 0; c < 4; c++) {
				if (k == 2) {
					const unsigned add[4] = {1, 100, 1000, 30000};
					uint16_t u;

					memcpy(&u, hb + i * bpp + 2 * c, 2);
					have[c] = u;
					want[c] = i + add[c];
				} else {
					const float w[4] = {v, 1.0f - v, 0.5f, 0.25f};

					if (k == 0) {
						__fp16 h;

						memcpy(&h, hb + i * bpp + 2 * c, 2);
						have[c] = h;
					} else
						have[c] = hb[i * bpp + c] / 255.0f;
					want[c] = w[c];
				}
				/* (8-bit unorm: within one step) */
				if (fabsf(have[c] - want[c]) > (k == 1 ? 0.5f / 255 + 1e-3f : 1e-3f) &&
				    hbad++ < 4)
					printf("  %s %s texel %u channel %u = %g, expected %g\n",
					    hkernels[k].UTF8String, hnames[k], i, c, have[c], want[c]);
			}
		}
		expect(done && hbad == 0, [NSString stringWithFormat:
		    @"%@ to %s: %u of 128 channels written right", hkernels[k], hnames[k], 128 - hbad]);
	}

	/* a shader write to an sRGB texture (Core Image's and CoreAnimation's
	 * targets): linear i/31 stored sRGB-encoded, within one step */
	{
		MTLTextureDescriptor *sd = [MTLTextureDescriptor
		    texture2DDescriptorWithPixelFormat: MTLPixelFormatRGBA8Unorm_sRGB
		    width: 8 height: 4 mipmapped: NO];
		sd.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
		sd.storageMode = MTLStorageModeShared;
		id<MTLTexture> st = [dev newTextureWithDescriptor: sd];
		expect(st != nil, @"newTextureWithDescriptor RGBA8Unorm_sRGB, shader write");
		uint8_t sb[8 * 4 * 4];
		memset(sb, 0, sizeof(sb));
		BOOL done = st != nil;
		if (st) {
			[st replaceRegion: MTLRegionMake2D(0, 0, 8, 4) mipmapLevel: 0 withBytes: sb
			    bytesPerRow: 32];
			done = dispatch(dev, lib, @"tt_wsrgb", ^(id<MTLComputeCommandEncoder> e) {
				[e setTexture: st atIndex: 0];
			});
			memset(sb, 0xee, sizeof(sb));
			[st getBytes: sb bytesPerRow: 32 fromRegion: MTLRegionMake2D(0, 0, 8, 4)
			    mipmapLevel: 0];
		}
		unsigned sbad = 0;
		for (unsigned i = 0; st && i < 32; i++) {
			float v = i / 31.0f;
			float e = v <= 0.0031308f ? 12.92f * v : 1.055f * powf(v, 1 / 2.4f) - 0.055f;
			int want = (int)lrintf(e * 255), alpha = sb[4 * i + 3];

			if ((abs(sb[4 * i] - want) > 1 || alpha != 255) && sbad++ < 4)
				printf("  tt_wsrgb texel %u = %u (alpha %u), expected %d (linear %d)\n",
				    i, sb[4 * i], alpha, want, (int)lrintf(v * 255));
		}
		expect(done && sbad == 0, [NSString stringWithFormat:
		    @"tt_wsrgb to RGBA8Unorm_sRGB: %u of 32 texels encoded right", 32 - sbad]);
	}

	/* texture views (WoW makes them for its shader resource views): an 8x4
	 * array of 4 layers, layer l texel i = 100 l + i, read through a 2D view
	 * of layer 2; a write through a 2D view of layer 1 read back from the
	 * array; an 8x8 texture's level 1 (4x4, 500 + i) through a one-level view
	 * (its level count 1 and width 4 read too); a cube view of a 6-layer
	 * array, face f all 10 f + 1 */
	td.textureType = MTLTextureType2DArray;
	td.pixelFormat = MTLPixelFormatR32Float;
	td.width = 8;
	td.height = 4;
	td.depth = 1;
	td.arrayLength = 4;
	td.mipmapLevelCount = 1;
	td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsagePixelFormatView;
	id<MTLTexture> va = [dev newTextureWithDescriptor: td];
	for (unsigned l = 0; va && l < 4; l++) {
		for (unsigned i = 0; i < 32; i++)
			v[i] = 100 * l + i;
		[va replaceRegion: MTLRegionMake2D(0, 0, 8, 4) mipmapLevel: 0 slice: l withBytes: v
		    bytesPerRow: 32 bytesPerImage: 128];
	}
	id<MTLTexture> v2 = [va newTextureViewWithPixelFormat: MTLPixelFormatR32Float
	    textureType: MTLTextureType2D levels: NSMakeRange(0, 1) slices: NSMakeRange(2, 1)];
	expect(v2 != nil, @"newTextureView 2D of an array's layer 2");
	probe(@"tt_v2d", v2, ^float (unsigned i) { return 200 + i % 32; });
	id<MTLTexture> w1 = [va newTextureViewWithPixelFormat: MTLPixelFormatR32Float
	    textureType: MTLTextureType2D levels: NSMakeRange(0, 1) slices: NSMakeRange(1, 1)];
	expect(w1 != nil, @"newTextureView 2D of an array's layer 1, writable");
	BOOL wrote = w1 && dispatch(dev, lib, @"tt_wv2d", ^(id<MTLComputeCommandEncoder> e) {
		[e setTexture: w1 atIndex: 0];
	});
	float back1[32];
	memset(back1, 0, sizeof(back1));
	if (va)
		[va getBytes: back1 bytesPerRow: 32 bytesPerImage: 128 fromRegion: MTLRegionMake2D(0, 0, 8, 4)
		    mipmapLevel: 0 slice: 1];
	unsigned vbad = 0;
	for (unsigned i = 0; i < 32; i++)
		vbad += back1[i] != 7000 + i;
	expect(wrote && vbad == 0, [NSString stringWithFormat: @"tt_wv2d: %u of 32 written through the view", 32 - vbad]);

	td.textureType = MTLTextureType2D;
	td.width = td.height = 8;
	td.arrayLength = 1;
	td.mipmapLevelCount = 2;
	id<MTLTexture> vm = [dev newTextureWithDescriptor: td];
	for (unsigned i = 0; i < 16; i++)
		v[i] = 500 + i;
	[vm replaceRegion: MTLRegionMake2D(0, 0, 4, 4) mipmapLevel: 1 withBytes: v bytesPerRow: 16];
	id<MTLTexture> vml = [vm newTextureViewWithPixelFormat: MTLPixelFormatR32Float
	    textureType: MTLTextureType2D levels: NSMakeRange(1, 1) slices: NSMakeRange(0, 1)];
	expect(vml != nil && vml.width == 4 && vml.mipmapLevelCount == 1,
	    @"newTextureView of level 1: 4 wide, one level");
	probe(@"tt_vmip", vml, ^float (unsigned i) { return 500 + i % 16 + 1000 + 400000; });

	td.textureType = MTLTextureType2DArray;
	td.width = td.height = 4;
	td.arrayLength = 6;
	td.mipmapLevelCount = 1;
	id<MTLTexture> vc = [dev newTextureWithDescriptor: td];
	for (unsigned f = 0; vc && f < 6; f++) {
		for (unsigned i = 0; i < 16; i++)
			v[i] = 10 * f + 1;
		[vc replaceRegion: MTLRegionMake2D(0, 0, 4, 4) mipmapLevel: 0 slice: f withBytes: v
		    bytesPerRow: 16 bytesPerImage: 64];
	}
	id<MTLTexture> vcube = [vc newTextureViewWithPixelFormat: MTLPixelFormatR32Float
	    textureType: MTLTextureTypeCube levels: NSMakeRange(0, 1) slices: NSMakeRange(0, 6)];
	expect(vcube != nil, @"newTextureView cube of a 6-layer array");
	probe(@"tt_cube", vcube, ^float (unsigned i) { return 10 * (i % 6) + 1; });
	td.usage = MTLTextureUsageShaderRead;

	/* BC1 (WoW's textures are block-compressed): 8 x 8, four 4 x 4 blocks of
	 * one colour each, colour0 (RGB565) red, green, blue, white over colour1
	 * black, every index 0: texels (1,0,0,1), (0,1,0,1), (0,0,1,1), (1,1,1,1),
	 * read back as r + 2g + 4b + 8a = 9, 10, 12, 15 */
	td.textureType = MTLTextureType2D;
	td.pixelFormat = MTLPixelFormatBC1_RGBA;
	td.width = td.height = 8;
	td.arrayLength = 1;
	id<MTLTexture> bc = [dev newTextureWithDescriptor: td];
	expect(bc != nil, @"newTextureWithDescriptor BC1_RGBA");
	const uint16_t colour0[4] = {0xf800, 0x07e0, 0x001f, 0xffff};
	uint8_t blocks[4][8];
	for (unsigned b = 0; b < 4; b++) {
		memset(blocks[b], 0, 8);
		memcpy(blocks[b], &colour0[b], 2);
	}
	static const float want[4] = {9, 10, 12, 15};
	[bc replaceRegion: MTLRegionMake2D(0, 0, 8, 8) mipmapLevel: 0 withBytes: blocks bytesPerRow: 16];
	probe(@"tt_bc", bc, ^float (unsigned i) {
		return want[((i / 8) % 8) / 4 * 2 + (i % 8) / 4];
	});
	/* the same blocks by a blit from a buffer, in reverse order */
	id<MTLTexture> bc2 = [dev newTextureWithDescriptor: td];
	id<MTLBuffer> bcb = [dev newBufferWithLength: 32 options: MTLResourceStorageModeShared];
	for (unsigned b = 0; b < 4; b++)
		memcpy((uint8_t *)bcb.contents + 8 * b, blocks[3 - b], 8);
	cb = [queue commandBuffer];
	blit = [cb blitCommandEncoder];
	if (bc2)
		[blit copyFromBuffer: bcb sourceOffset: 0 sourceBytesPerRow: 16 sourceBytesPerImage: 32
		    sourceSize: MTLSizeMake(8, 8, 1) toTexture: bc2 destinationSlice: 0
		    destinationLevel: 0 destinationOrigin: MTLOriginMake(0, 0, 0)];
	[blit endEncoding];
	[cb commit];
	[cb waitUntilCompleted];
	probe(@"tt_bc", bc2, ^float (unsigned i) {
		return want[3 - (((i / 8) % 8) / 4 * 2 + (i % 8) / 4)];
	});
}

int
main(int argc, char **argv)
{
	@autoreleasepool {
		NSString *path = argc > 1 ? @(argv[1]) :
		    [metal_run_dir() stringByAppendingPathComponent: @"runtest.metallib"];
		NSString *triPath = argc > 2 ? @(argv[2]) :
		    [metal_run_dir() stringByAppendingPathComponent: @"tritest.metallib"];
		id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
		expect(dev != nil, @"MTLCreateSystemDefaultDevice");
		if (!dev)
			return 1;
		printf("device: %s\n", dev.name.UTF8String);
		/* MTLTEST_FETCH=1: the framebuffer fetch tests alone */
		if (getenv("MTLTEST_FETCH") != NULL) {
			fetchColor1(dev);
			fetchMask(dev);
			fetchGlyphs(dev);
			printf("mtltest: %d/%d passed\n", passed, passed + failed);
			return failed != 0;
		}

		NSError *err = nil;
		id<MTLLibrary> lib = [dev newLibraryWithURL: [NSURL fileURLWithPath: path] error: &err];
		expect(lib != nil, [NSString stringWithFormat: @"newLibraryWithURL (%@)",
		    err ? err.localizedDescription : @"no error"]);
		if (!lib)
			return 1;
		printf("functions: %s\n", [lib.functionNames componentsJoinedByString: @" "].UTF8String);

		run(dev, lib, @"mul_add", NULL, 3, 7);
		const uint32_t k[2] = {5, 11};
		run(dev, lib, @"cmul", k, 5, 11);
		textures(dev, lib);
		source(dev);
		nullphi(dev);
		textypes(dev);
		blurChain(dev);
		derivatives(dev);
		samplerSlots(dev);
		manyPasses(dev);
		fetchColor1(dev);
		fetchMask(dev);
		fetchGlyphs(dev);

		id<MTLLibrary> tri = [dev newLibraryWithURL: [NSURL fileURLWithPath: triPath] error: &err];
		expect(tri != nil, [NSString stringWithFormat: @"newLibraryWithURL tritest (%@)",
		    err ? err.localizedDescription : @"no error"]);
		if (tri) {
			render(dev, tri);
			primitiveRestart(dev, tri);
			renderLevels(dev, tri);
			visibility(dev, tri);
			depthonly(dev);
			scratch(dev);
			wowfull(dev);
			indirect(dev, lib, tri);
			icb(dev, tri);
			heaps(dev, lib, tri);
			events(dev, lib);
			blits(dev);
		}

		printf("mtltest: %d/%d passed\n", passed, passed + failed);
		return failed != 0;
	}
}
