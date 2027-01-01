/*
 * nocopytest: Metal on the caller's memory without a copy, through Darling's
 * Metal.framework and Indium on the M5: -newBufferWithBytesNoCopy: (Indium's
 * newBufferNoCopy, Mesa's agx_bo_import_host_ptr, agxdrm's GEM_USERPTR) and
 * -[MTLBuffer newTextureWithDescriptor:offset:bytesPerRow:] (a linear
 * texture in the buffer's memory).
 *
 * The memory is an IOSurface's (darwin.ko's IOSurfaceRoot, method 0): its
 * pixels come in 16K blocks, physically contiguous, mapped 16K-aligned,
 * which agxdrm takes (the GPU's pages are 16K, the kernel's 4K). This is
 * how the paravirtual GPU's host (darwin/pvgpu/darwin-display-host) draws into the
 * Apple root's surfaces and reads its buffers in place.
 *
 * Checked: the CPU's writes are what a GPU blit reads; a render pass that
 * clears a texture on the buffer leaves its texels in the surface's memory;
 * a blit into the texture shows there too; the deallocator runs when the
 * buffer goes; memory that isn't 16K-aligned is refused.
 *
 * Build: sh nocopytest.sh.  Run: ./nocopytest
 */
#define	IOKIT	1
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <mach/mach.h>
#include <stdio.h>
#include <string.h>

#include "iokit_user.c"

extern kern_return_t host_get_io_master(host_t, mach_port_t *);

#define	W	256		/* the surface: 256x64 BGRA, rows 1024 bytes */
#define	H	64
#define	BPR	(W * 4)
#define	SIZE	(BPR * H)	/* 64K: four 16K blocks */

static int checks, failures;

static void
expect(int ok, const char *what)
{

	checks++;
	if (!ok)
		failures++;
	printf("%s: %s\n", ok ? "ok" : "FAIL", what);
}

static mach_msg_type_number_t
match1(char *buf, const char *key, const char *str)
{
	uint32_t *w = (uint32_t *)buf, n = 0, len;

	w[n++] = 0x000000d3;
	w[n++] = 0x80000000 | 0x01000000 | 1;
	len = strlen(key) + 1;
	w[n++] = 0x08000000 | len;
	memset(&w[n], 0, (len + 3) & ~3);
	memcpy(&w[n], key, len);
	n += (len + 3) / 4;
	len = strlen(str);
	w[n++] = 0x80000000 | 0x09000000 | len;
	memset(&w[n], 0, (len + 3) & ~3);
	memcpy(&w[n], str, len);
	n += (len + 3) / 4;
	return (n * 4);
}

/* libkern binary serialization: a dictionary of n numbers (32 bits) */
static uint32_t
numdict(char *buf, const char *const *keys, const uint32_t *vals, int n)
{
	uint32_t *w = (uint32_t *)buf, k = 0, len;
	int i;

	w[k++] = 0x000000d3;
	w[k++] = 0x80000000 | 0x01000000 | n;
	for (i = 0; i < n; i++) {
		len = strlen(keys[i]) + 1;
		w[k++] = 0x08000000 | len;
		memset(&w[k], 0, (len + 3) & ~3);
		memcpy(&w[k], keys[i], len);
		k += (len + 3) / 4;
		w[k++] = (i == n - 1 ? 0x80000000 : 0) | 0x04000000 | 32;
		w[k++] = vals[i];
		w[k++] = 0;
	}
	return (k * 4);
}

/* A W x H BGRA IOSurface, mapped in this task: its pixels, or NULL. */
static uint32_t *
surface(void)
{
	static const char *const keys[] = { "IOSurfaceWidth",
	    "IOSurfaceHeight", "IOSurfaceBytesPerElement",
	    "IOSurfacePixelFormat" };
	static const uint32_t vals[] = { W, H, 4, 0x42475241 };
	static io_struct_inband_t sout;
	NDR_record_t ndr = NDR_record;
	mach_port_t main_port, conn = MACH_PORT_NULL;
	mach_msg_type_number_t soutcnt = 3176, scnt = 0;
	mach_vm_size_t oolsize = 0;
	io_object_t root = MACH_PORT_NULL;
	kern_return_t kr, result = -1;
	uint64_t in[1] = { 0 }, out[2];
	char m[256], sin[512];

	host_get_io_master(mach_host_self(), &main_port);
	io_service_get_matching_service_bin(main_port, m,
	    match1(m, "IOProviderClass", "IOSurfaceRoot"), &root);
	if (root == MACH_PORT_NULL || io_service_open_extended(root,
	    mach_task_self(), 0, ndr, NULL, 0, &result, &conn) !=
	    KERN_SUCCESS || result != 0)
		return (NULL);
	kr = io_connect_method(conn, 0, in, 1, sin, numdict(sin, keys, vals, 4),
	    0, 0, sout, &soutcnt, out, &scnt, 0, &oolsize);
	if (kr != KERN_SUCCESS || *(uint64_t *)sout == 0 ||
	    *(uint64_t *)(sout + 56) != BPR)
		return (NULL);
	return ((uint32_t *)(uintptr_t)*(uint64_t *)sout);
}

static void
run(id<MTLCommandQueue> q, void (^encode)(id<MTLCommandBuffer>))
{
	id<MTLCommandBuffer> cb = [q commandBuffer];

	encode(cb);
	[cb commit];
	[cb waitUntilCompleted];
	if (cb.error != nil)
		printf("  command buffer: %s\n",
		    cb.error.localizedDescription.UTF8String);
}

int
main(void)
{
	@autoreleasepool {
	id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
	id<MTLCommandQueue> q = [dev newCommandQueue];
	__block int deallocated = 0;
	uint32_t *px, bad, i;

	setvbuf(stdout, NULL, _IONBF, 0);
	px = surface();
	expect(px != NULL && ((uintptr_t)px & 0x3fff) == 0,
	    "an IOSurface's pixels, mapped 16K-aligned");
	if (px == NULL)
		return (1);
	for (i = 0; i < SIZE / 4; i++)
		px[i] = 0x11000000 + i;

	@autoreleasepool {
	id<MTLBuffer> buf = [dev newBufferWithBytesNoCopy:px length:SIZE
	    options:MTLResourceStorageModeShared
	    deallocator:^(void *p, NSUInteger n) {
		deallocated = p == px && n == SIZE ? 1 : -1;
	}];
	expect(buf != nil && buf.contents == px && buf.length == SIZE,
	    "newBufferWithBytesNoCopy: the surface's memory, contents its "
	    "pointer");
	if (buf == nil)
		return (1);

	/* the GPU reads the CPU's writes */
	id<MTLBuffer> copy = [dev newBufferWithLength:SIZE
	    options:MTLResourceStorageModeShared];
	run(q, ^(id<MTLCommandBuffer> cb) {
		id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
		[b copyFromBuffer:buf sourceOffset:0 toBuffer:copy
		    destinationOffset:0 size:SIZE];
		[b endEncoding];
	});
	for (bad = 0, i = 0; i < SIZE / 4; i++)
		bad += ((uint32_t *)copy.contents)[i] != 0x11000000 + i;
	expect(bad == 0, "a blit reads what the CPU wrote, no copy made");

	/* a linear texture on it: a render pass clears it into the memory */
	MTLTextureDescriptor *td = [MTLTextureDescriptor
	    texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
	    width:W height:H mipmapped:NO];
	td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
	td.storageMode = MTLStorageModeShared;
	id<MTLTexture> tex = [buf newTextureWithDescriptor:td offset:0
	    bytesPerRow:BPR];
	expect(tex != nil && tex.width == W && tex.height == H,
	    "newTextureWithDescriptor:offset:bytesPerRow: on it");
	if (tex != nil) {
		run(q, ^(id<MTLCommandBuffer> cb) {
			MTLRenderPassDescriptor *rp =
			    [MTLRenderPassDescriptor renderPassDescriptor];
			rp.colorAttachments[0].texture = tex;
			rp.colorAttachments[0].loadAction = MTLLoadActionClear;
			rp.colorAttachments[0].storeAction =
			    MTLStoreActionStore;
			rp.colorAttachments[0].clearColor =
			    MTLClearColorMake(1, 0.5, 0, 1);
			[[cb renderCommandEncoderWithDescriptor:rp]
			    endEncoding];
		});
		/* BGRA: blue 0, green 0x80 (0.5 rounds to 128), red 0xff */
		for (bad = 0, i = 0; i < SIZE / 4; i++)
			bad += (px[i] & 0xffffff00) != 0xffff8000 &&
			    (px[i] & 0xffffff00) != 0xffff7f00;
		expect(bad == 0, "a render pass clearing the texture leaves "
		    "its texels in the surface's memory");
		if (bad)
			printf("  %u texels wrong; px[0] %#x px[%u] %#x\n",
			    bad, px[0], W + 1, px[W + 1]);

		/* the CPU's texels are the texture's: blit them out */
		for (i = 0; i < SIZE / 4; i++)
			px[i] = 0x22000000 + i;
		id<MTLBuffer> out = [dev newBufferWithLength:SIZE
		    options:MTLResourceStorageModeShared];
		run(q, ^(id<MTLCommandBuffer> cb) {
			id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
			[b copyFromTexture:tex sourceSlice:0 sourceLevel:0
			    sourceOrigin:MTLOriginMake(0, 0, 0)
			    sourceSize:MTLSizeMake(W, H, 1) toBuffer:out
			    destinationOffset:0 destinationBytesPerRow:BPR
			    destinationBytesPerImage:SIZE];
			[b endEncoding];
		});
		for (bad = 0, i = 0; i < SIZE / 4; i++)
			bad += ((uint32_t *)out.contents)[i] != 0x22000000 + i;
		expect(bad == 0, "the CPU's writes to the memory are the "
		    "texture's texels (a blit from it)");
	}

	/*
	 * Draws into the linear texture are painted in order, as
	 * WindowServer composes a frame into a surface: the surface is
	 * LOADED, a second color attachment is memoryless and unwritten
	 * (RGBA16Float, write mask 0), and in one pass an opaque quad fills
	 * the target, a second pipeline's opaque quad covers it, a third
	 * draw covers the left half.
	 */
	if (tex != nil) {
		NSError *err = nil;
		id<MTLLibrary> lib = [dev newLibraryWithSource:
		    @"#include <metal_stdlib>\nusing namespace metal;\n"
		    "struct V { float4 p [[position]]; half4 c; };\n"
		    "vertex V vs(uint vid [[vertex_id]], constant float4 *q "
		    "[[buffer(0)]]) {\n"
		    "  V v; float2 a = float2(vid & 1, vid >> 1);\n"
		    "  v.p = float4(mix(q[0].xy, q[0].zw, a), 0.0, 1.0);\n"
		    "  v.c = half4(q[1]); return v;\n"
		    "}\n"
		    "fragment half4 fs(V v [[stage_in]]) { return v.c; }\n"
		    "fragment half4 fs2(V v [[stage_in]]) { return v.c.xyzw; }\n"
		    options:nil error:&err];
		MTLRenderPipelineDescriptor *pd =
		    [MTLRenderPipelineDescriptor new];
		MTLTextureDescriptor *md = [MTLTextureDescriptor
		    texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
		    width:W height:H mipmapped:NO];
		id<MTLRenderPipelineState> p1, p2;
		id<MTLTexture> mt;
		static const float quads[3][8] = {
			{ -1, -1, 1, 1, 1, 1, 1, 1 },	/* white, all of it */
			{ -1, -1, 1, 1, 0, 1, 0, 1 },	/* green over it */
			{ -1, -1, 0, 1, 0, 0, 1, 1 },	/* blue, the left */
		};
		unsigned left = 0, right = 0;

		md.usage = MTLTextureUsageRenderTarget;
		/* (private: what darwin-display-host gives a guest's memoryless one) */
		md.storageMode = MTLStorageModePrivate;
		mt = [dev newTextureWithDescriptor:md];
		pd.vertexFunction = [lib newFunctionWithName:@"vs"];
		pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
		pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
		pd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
		pd.colorAttachments[1].writeMask = MTLColorWriteMaskNone;
		p1 = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
		pd.fragmentFunction = [lib newFunctionWithName:@"fs2"];
		p2 = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
		expect(mt != nil && p1 != nil && p2 != nil, "two pipelines "
		    "and a memoryless second attachment");
		if (mt != nil && p1 != nil && p2 != nil) {
			for (i = 0; i < SIZE / 4; i++)
				px[i] = 0xff101010;
			run(q, ^(id<MTLCommandBuffer> cb) {
				MTLRenderPassDescriptor *rp =
				    [MTLRenderPassDescriptor
				    renderPassDescriptor];
				id<MTLRenderCommandEncoder> e;
				unsigned k;

				rp.colorAttachments[0].texture = tex;
				rp.colorAttachments[0].loadAction =
				    MTLLoadActionLoad;
				rp.colorAttachments[0].storeAction =
				    MTLStoreActionStore;
				rp.colorAttachments[1].texture = mt;
				rp.colorAttachments[1].loadAction =
				    MTLLoadActionDontCare;
				rp.colorAttachments[1].storeAction =
				    MTLStoreActionDontCare;
				e = [cb renderCommandEncoderWithDescriptor:rp];
				for (k = 0; k < 3; k++) {
					id<MTLBuffer> b = [dev
					    newBufferWithBytes:quads[k]
					    length:sizeof(quads[k]) options:
					    MTLResourceStorageModeShared];

					[e setRenderPipelineState:k == 1 ? p2 :
					    p1];
					[e setVertexBuffer:b offset:0 atIndex:0];
					[e drawPrimitives:
					    MTLPrimitiveTypeTriangleStrip
					    vertexStart:0 vertexCount:4];
				}
				[e endEncoding];
			});
			for (i = 0; i < SIZE / 4; i++) {
				if (i % W < W / 2)
					left += px[i] == 0xff0000ff;
				else
					right += px[i] == 0xff00ff00;
			}
			expect(left == SIZE / 8 && right == SIZE / 8, "three "
			    "draws in a pass into the loaded surface: each "
			    "pixel shows the last over it");
			if (left != SIZE / 8 || right != SIZE / 8)
				printf("  left blue %u of %u, right green %u of "
				    "%u; px[4] %#x px[%u] %#x\n", left, SIZE / 8,
				    right, SIZE / 8, px[4], W - 4, px[W - 4]);
		}
	}

	/*
	 * A linear R32Uint texture on it that a kernel writes (shader write:
	 * its PBE descriptor; the Language Chooser's background pass writes
	 * R32Uint and RGBA32Uint views of IOSurfaces): the texels land in
	 * the memory.
	 */
	{
		MTLTextureDescriptor *wd = [MTLTextureDescriptor
		    texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint
		    width:W height:H mipmapped:NO];
		NSError *err = nil;
		id<MTLLibrary> lib = [dev newLibraryWithSource:
		    @"#include <metal_stdlib>\nusing namespace metal;\n"
		    "kernel void fill(texture2d<uint, access::write> t "
		    "[[texture(0)]], uint2 p [[thread_position_in_grid]]) {\n"
		    "  t.write(uint4(0x33000000u + p.y * 4096u + p.x), p);\n"
		    "}\n" options:nil error:&err];
		id<MTLComputePipelineState> cp = lib == nil ? nil :
		    [dev newComputePipelineStateWithFunction:
		    [lib newFunctionWithName:@"fill"] error:&err];
		id<MTLTexture> wt;

		wd.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
		wd.storageMode = MTLStorageModeShared;
		wt = [buf newTextureWithDescriptor:wd offset:0 bytesPerRow:BPR];
		expect(wt != nil, "a linear R32Uint texture to write, on it");
		if (wt != nil && cp != nil) {
			memset(px, 0, SIZE);
			run(q, ^(id<MTLCommandBuffer> cb) {
				id<MTLComputeCommandEncoder> e =
				    [cb computeCommandEncoder];
				[e setComputePipelineState:cp];
				[e setTexture:wt atIndex:0];
				[e dispatchThreads:MTLSizeMake(W, H, 1)
				    threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
				[e endEncoding];
			});
			for (bad = 0, i = 0; i < SIZE / 4; i++)
				bad += px[i] != 0x33000000u + (i / W) * 4096u +
				    i % W;
			expect(bad == 0, "a kernel's writes to it are in the "
			    "memory");
			if (bad)
				printf("  %u texels wrong; px[0] %#x px[%u] %#x\n",
				    bad, px[0], W + 1, px[W + 1]);
		} else if (cp == nil)
			printf("  no kernel: %s\n",
			    err.localizedDescription.UTF8String);
	}
	/*
	 * The same through an RGBA32Uint view a quarter as wide (16 bytes
	 * a texel: four of the surface's pixels), as VideoToolbox's kernels
	 * write the tiles of a HEIC wallpaper into BGRA surfaces: each
	 * texel's four words land in its four pixels.
	 */
	{
		MTLTextureDescriptor *wd = [MTLTextureDescriptor
		    texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Uint
		    width:W / 4 height:H mipmapped:NO];
		NSError *err = nil;
		id<MTLLibrary> lib = [dev newLibraryWithSource:
		    @"#include <metal_stdlib>\nusing namespace metal;\n"
		    "kernel void fill4(texture2d<uint, access::write> t "
		    "[[texture(0)]], uint2 p [[thread_position_in_grid]]) {\n"
		    "  uint b = 0x44000000u + p.y * 4096u + p.x * 4u;\n"
		    "  t.write(uint4(b, b + 1u, b + 2u, b + 3u), p);\n"
		    "}\n" options:nil error:&err];
		id<MTLComputePipelineState> cp = lib == nil ? nil :
		    [dev newComputePipelineStateWithFunction:
		    [lib newFunctionWithName:@"fill4"] error:&err];
		id<MTLTexture> wt;

		wd.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
		wd.storageMode = MTLStorageModeShared;
		wt = [buf newTextureWithDescriptor:wd offset:0 bytesPerRow:BPR];
		expect(wt != nil, "a linear RGBA32Uint texture a quarter as "
		    "wide, on it");
		if (wt != nil && cp != nil) {
			memset(px, 0, SIZE);
			run(q, ^(id<MTLCommandBuffer> cb) {
				id<MTLComputeCommandEncoder> e =
				    [cb computeCommandEncoder];
				[e setComputePipelineState:cp];
				[e setTexture:wt atIndex:0];
				[e dispatchThreads:MTLSizeMake(W / 4, H, 1)
				    threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
				[e endEncoding];
			});
			for (bad = 0, i = 0; i < SIZE / 4; i++)
				bad += px[i] != 0x44000000u + (i / W) * 4096u +
				    i % W;
			expect(bad == 0, "a kernel's RGBA32Uint texels are "
			    "four pixels each in the memory");
			if (bad)
				printf("  %u words wrong; px[0..7] %#x %#x %#x "
				    "%#x %#x %#x %#x %#x; px[%u] %#x\n", bad,
				    px[0], px[1], px[2], px[3], px[4], px[5],
				    px[6], px[7], W, px[W]);
		} else if (cp == nil)
			printf("  no kernel: %s\n",
			    err.localizedDescription.UTF8String);
	}
	/*
	 * A kernel READS a linear R8 texture on the memory (512x128, rows
	 * 512 bytes: the luma plane of a HEIC tile is such a texture) and
	 * writes what it read into an ordinary texture: each texel is the
	 * byte at y * 512 + x.
	 */
	{
		MTLTextureDescriptor *rd = [MTLTextureDescriptor
		    texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm
		    width:512 height:SIZE / 512 mipmapped:NO];
		MTLTextureDescriptor *od = [MTLTextureDescriptor
		    texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint
		    width:512 height:SIZE / 512 mipmapped:NO];
		NSError *err = nil;
		id<MTLLibrary> lib = [dev newLibraryWithSource:
		    @"#include <metal_stdlib>\nusing namespace metal;\n"
		    "kernel void rd8(texture2d<float, access::read> s "
		    "[[texture(0)]], texture2d<uint, access::write> t "
		    "[[texture(1)]], uint2 p [[thread_position_in_grid]]) {\n"
		    "  t.write(uint4(uint(s.read(p).x * 255.0 + 0.5)), p);\n"
		    "}\n" options:nil error:&err];
		id<MTLComputePipelineState> cp = lib == nil ? nil :
		    [dev newComputePipelineStateWithFunction:
		    [lib newFunctionWithName:@"rd8"] error:&err];
		id<MTLTexture> rt, ot;
		uint8_t *b8 = (uint8_t *)px;
		uint32_t *o32 = malloc(SIZE * 4);

		rd.usage = MTLTextureUsageShaderRead;
		rd.storageMode = MTLStorageModeShared;
		od.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
		od.storageMode = MTLStorageModeShared;
		for (i = 0; i < SIZE; i++)
			b8[i] = (uint8_t)(i * 7 + (i >> 9) * 13);
		rt = [buf newTextureWithDescriptor:rd offset:0 bytesPerRow:512];
		ot = [dev newTextureWithDescriptor:od];
		expect(rt != nil && ot != nil, "a linear R8 texture (512 "
		    "wide, rows 512 bytes) on it");
		if (rt != nil && ot != nil && cp != nil) {
			run(q, ^(id<MTLCommandBuffer> cb) {
				id<MTLComputeCommandEncoder> e =
				    [cb computeCommandEncoder];
				[e setComputePipelineState:cp];
				[e setTexture:rt atIndex:0];
				[e setTexture:ot atIndex:1];
				/* 32x32 groups, as VideoToolbox's (the
				 * largest a group can be) */
				[e dispatchThreadgroups:MTLSizeMake(512 / 32,
				    SIZE / 512 / 32, 1)
				    threadsPerThreadgroup:MTLSizeMake(32, 32,
				    1)];
				[e endEncoding];
			});
			[ot getBytes:o32 bytesPerRow:512 * 4
			    fromRegion:MTLRegionMake2D(0, 0, 512, SIZE / 512)
			    mipmapLevel:0];
			for (bad = 0, i = 0; i < SIZE; i++)
				bad += o32[i] != b8[i];
			expect(bad == 0, "a kernel reads its texels: the "
			    "bytes, row after row");
			if (bad)
				printf("  %u texels wrong; row 1 reads %u %u %u "
				    "(memory there %u %u %u; at 16: %u %u %u)\n",
				    bad, o32[512], o32[513], o32[514], b8[512],
				    b8[513], b8[514], b8[16], b8[17], b8[18]);
		} else if (cp == nil)
			printf("  no kernel: %s\n",
			    err.localizedDescription.UTF8String);
		free(o32);
	}
	/*
	 * Rows of other lengths than a power of two, and a start inside the
	 * memory: CoreAnimation makes such textures on images the CPU
	 * unpacked (Safari's Start Page pictures, 500 and 260 pixels wide,
	 * were slanted strips).  Each pixel is its own index in the memory;
	 * a kernel reads and samples them, and a blit copies them.
	 */
	{
		static const struct { uint32_t w, bpr, off; } rows[] = {
			{ 256, 1024, 0 }, { 256, 1024, 256 }, { 260, 1040, 0 },
			{ 260, 1040, 256 }, { 264, 1056, 0 }, { 272, 1088, 0 },
			{ 260, 1088, 0 }, { 288, 1152, 0 }, { 500, 2000, 0 },
			{ 114, 456, 0 }, { 114, 464, 0 }, { 36, 144, 0 },
		};
		static const char *const how[] = { "read", "sampled",
		    "blitted" };
		NSError *err = nil;
		id<MTLLibrary> lib = [dev newLibraryWithSource:
		    @"#include <metal_stdlib>\nusing namespace metal;\n"
		    "kernel void rdrows(texture2d<float> s [[texture(0)]],\n"
		    "    device uint *o [[buffer(0)]],\n"
		    "    constant uint2 &n [[buffer(1)]],\n"
		    "    uint2 p [[thread_position_in_grid]]) {\n"
		    "  constexpr sampler c(coord::pixel, filter::nearest);\n"
		    "  uint i = p.y * n.x + p.x;\n"
		    "  o[i] = pack_float_to_unorm4x8(s.read(p));\n"
		    "  o[n.x * n.y + i] = pack_float_to_unorm4x8(\n"
		    "      s.sample(c, float2(p) + 0.5, level(0)));\n"
		    "}\n" options:nil error:&err];
		id<MTLComputePipelineState> cp = lib == nil ? nil :
		    [dev newComputePipelineStateWithFunction:
		    [lib newFunctionWithName:@"rdrows"] error:&err];
		id<MTLBuffer> out = [dev newBufferWithLength:3 * SIZE
		    options:MTLResourceStorageModeShared];
		const uint32_t *o = out.contents;
		uint32_t t, k, x, y, h, w, first;
		char what[96];

		if (cp == nil)
			printf("  no kernel: %s\n",
			    err.localizedDescription.UTF8String);
		for (i = 0; i < SIZE / 4; i++)
			px[i] = i;
		for (t = 0; cp != nil && t < sizeof(rows) / sizeof(rows[0]);
		    t++) {
			MTLTextureDescriptor *rd;
			id<MTLTexture> rt;

			w = rows[t].w;
			h = (SIZE - rows[t].off) / rows[t].bpr;
			rd = [MTLTextureDescriptor
			    texture2DDescriptorWithPixelFormat:
			    MTLPixelFormatRGBA8Unorm width:w height:h
			    mipmapped:NO];
			rd.usage = MTLTextureUsageShaderRead;
			rd.storageMode = MTLStorageModeShared;
			rt = [buf newTextureWithDescriptor:rd
			    offset:rows[t].off bytesPerRow:rows[t].bpr];
			if (rt == nil) {
				printf("  %u wide, rows %u bytes, at %u: "
				    "refused\n", w, rows[t].bpr, rows[t].off);
				/* AGX's rows are 16 bytes' multiples */
				expect(rows[t].bpr % 16 != 0, "refused only "
				    "when its rows aren't 16-byte multiples");
				continue;
			}
			memset(out.contents, 0xff, 3 * SIZE);
			run(q, ^(id<MTLCommandBuffer> cb) {
				const uint32_t n[2] = { w, h };
				id<MTLComputeCommandEncoder> e =
				    [cb computeCommandEncoder];
				id<MTLBlitCommandEncoder> b;

				[e setComputePipelineState:cp];
				[e setTexture:rt atIndex:0];
				[e setBuffer:out offset:0 atIndex:0];
				[e setBytes:n length:sizeof(n) atIndex:1];
				[e dispatchThreadgroups:MTLSizeMake(w, h, 1)
				    threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
				[e endEncoding];
				b = [cb blitCommandEncoder];
				[b copyFromTexture:rt sourceSlice:0
				    sourceLevel:0
				    sourceOrigin:MTLOriginMake(0, 0, 0)
				    sourceSize:MTLSizeMake(w, h, 1)
				    toBuffer:out destinationOffset:8 * w * h
				    destinationBytesPerRow:4 * w
				    destinationBytesPerImage:4 * w * h];
				[b endEncoding];
			});
			for (k = 0; k < 3; k++) {
				for (bad = first = 0, y = 0; y < h; y++)
					for (x = 0; x < w; x++)
						if (o[(k * h + y) * w + x] !=
						    (rows[t].off + y *
						    rows[t].bpr) / 4 + x &&
						    bad++ == 0)
							first = y * w + x;
				snprintf(what, sizeof(what), "%u wide, rows %u "
				    "bytes, at %u: %s right", w, rows[t].bpr,
				    rows[t].off, how[k]);
				expect(bad == 0, what);
				if (bad)
					printf("  %u of %u wrong, first (%u, "
					    "%u): pixel %u; rows start at "
					    "%u %u %u %u\n", bad, w * h,
					    first % w, first / w,
					    o[k * w * h + first],
					    o[k * w * h], o[(k * h + 1) * w],
					    o[(k * h + 2) * w],
					    o[(k * h + 3) * w]);
			}
		}
	}
	tex = nil;
	buf = nil;
	copy = nil;
	}
	expect(deallocated == 1, "the deallocator runs when the buffer goes, "
	    "with its pointer and length");

	/* not 16K pages: refused */
	id<MTLBuffer> odd = [dev newBufferWithBytesNoCopy:px + 1024
	    length:SIZE / 2 options:MTLResourceStorageModeShared
	    deallocator:nil];
	expect(odd == nil, "memory not 16K-aligned: refused");

	printf("nocopytest: %d/%d passed\n", checks - failures, checks);
	}
	return (failures != 0);
}
