/*
 * kerneltest: what a kernel gets from its encoder, on the GPU, with shaders
 * compiled from source:
 *   - setThreadgroupMemoryLength: one, and three, [[threadgroup(n)]]
 *     arguments beside a threadgroup array of the kernel's own.  Every
 *     thread writes its own element of each, and after a barrier reads its
 *     neighbour's: arguments that overlapped, or memory not reserved, give
 *     wrong sums.  Two dispatches of one encoder use different lengths.
 *   - half and ushort reads of a read_write texture.
 *
 * Build: sh mtltest.sh kerneltest. It runs outside macOS and in it.
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static NSString *const source = @
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"kernel void one(device uint *out [[buffer(0)]],\n"
"    threadgroup uint *a [[threadgroup(0)]],\n"
"    uint i [[thread_index_in_threadgroup]],\n"
"    uint n [[threads_per_threadgroup]],\n"
"    uint g [[thread_position_in_grid]]) {\n"
"	a[i] = g * 3 + 1;\n"
"	threadgroup_barrier(mem_flags::mem_threadgroup);\n"
"	out[g] = a[(i + 1) % n];\n"
"}\n"
"kernel void three(device uint *out [[buffer(0)]],\n"
"    threadgroup uchar *a [[threadgroup(0)]],\n"
"    threadgroup uint4 *b [[threadgroup(1)]],\n"
"    threadgroup ushort *c [[threadgroup(2)]],\n"
"    uint i [[thread_index_in_threadgroup]],\n"
"    uint n [[threads_per_threadgroup]],\n"
"    uint g [[thread_position_in_grid]]) {\n"
"	threadgroup uint own[64];\n"
"	own[i] = g;\n"
"	a[i] = uchar(g);\n"
"	b[i] = uint4(g, g + 1, g + 2, g + 3);\n"
"	c[i] = ushort(g * 5);\n"
"	threadgroup_barrier(mem_flags::mem_threadgroup);\n"
"	uint k = (i + 1) % n;\n"
"	out[g] = own[k] * 1000003u + a[k] * 8191u + b[k].w * 127u + c[k];\n"
"}\n"
"kernel void halves(texture2d<half, access::read_write> t [[texture(0)]],\n"
"    uint2 g [[thread_position_in_grid]]) {\n"
"	half4 v = t.read(g);\n"
"	t.write(half4(v.bgr * 2.0h, v.a + 1.0h), g);\n"
"}\n"
"kernel void shorts(texture2d<ushort, access::read_write> t [[texture(0)]],\n"
"    uint2 g [[thread_position_in_grid]]) {\n"
"	ushort4 v = t.read(g);\n"
"	t.write(ushort4(v.wzy, v.x + 7), g);\n"
"}\n";

static int passed, failed;
static id<MTLDevice> dev;
static id<MTLCommandQueue> queue;
static id<MTLLibrary> lib;

static void
expect(BOOL ok, NSString *what)
{
	printf("%s: %s\n", ok ? "ok" : "FAIL", what.UTF8String);
	if (ok)
		passed++;
	else
		failed++;
}

static id<MTLComputePipelineState>
pipeline(NSString *name)
{
	NSError *err = nil;
	id<MTLFunction> f = [lib newFunctionWithName: name];
	id<MTLComputePipelineState> ps = f == nil ? nil :
	    [dev newComputePipelineStateWithFunction: f error: &err];

	if (ps == nil)
		expect(NO, [NSString stringWithFormat: @"%@: pipeline (%@)", name,
		    err.localizedDescription]);
	return (ps);
}

/* thread G's neighbour in its group of N */
static unsigned
neighbour(unsigned g, unsigned n)
{
	return (g / n * n + (g % n + 1) % n);
}

#define	GROUPS	16

static void
memory(void)
{
	id<MTLComputePipelineState> one = pipeline(@"one"), three =
	    pipeline(@"three");
	id<MTLCommandBuffer> cb = [queue commandBuffer];
	id<MTLComputeCommandEncoder> e;
	static const unsigned sizes[2] = { 16, 64 };
	id<MTLBuffer> out[4];

	if (one == nil || three == nil)
		return;
	e = [cb computeCommandEncoder];
	for (unsigned k = 0; k < 4; k++) {
		const unsigned n = sizes[k % 2];

		out[k] = [dev newBufferWithLength: 4 * 64 * GROUPS
		    options: MTLResourceStorageModeShared];
		[e setComputePipelineState: k < 2 ? one : three];
		[e setBuffer: out[k] offset: 0 atIndex: 0];
		[e setThreadgroupMemoryLength: k < 2 ? 4 * n : n atIndex: 0];
		[e setThreadgroupMemoryLength: 16 * n atIndex: 1];
		[e setThreadgroupMemoryLength: 2 * n atIndex: 2];
		[e dispatchThreadgroups: MTLSizeMake(GROUPS, 1, 1)
		    threadsPerThreadgroup: MTLSizeMake(n, 1, 1)];
	}
	[e endEncoding];
	[cb commit];
	[cb waitUntilCompleted];
	for (unsigned k = 0; k < 4; k++) {
		const unsigned n = sizes[k % 2];
		const unsigned *p = out[k].contents;
		unsigned wrong = 0;

		for (unsigned g = 0; g < n * GROUPS; g++) {
			const unsigned m = neighbour(g, n);

			wrong += p[g] != (k < 2 ? m * 3 + 1 : m * 1000003u +
			    (m & 255) * 8191u + (m + 3) * 127u +
			    ((m * 5) & 65535));
		}
		expect(wrong == 0, [NSString stringWithFormat: @"%s, groups of %u: "
		    "%u of %u values wrong", k < 2 ? "one threadgroup argument" :
		    "three threadgroup arguments", n, wrong, n * GROUPS]);
	}
}

#define	W	70
#define	H	50
#define	ROW	1024	/* 8 bytes a texel, a multiple of 256 */

/* a 16-bit FORMAT's texture of V, KERNEL run on it, must give WANT */
static void
read_write(NSString *kernel, MTLPixelFormat format,
    uint16_t (^v)(unsigned x, unsigned y, unsigned c),
    uint16_t (^want)(unsigned x, unsigned y, unsigned c))
{
	id<MTLComputePipelineState> ps = pipeline(kernel);
	MTLTextureDescriptor *d = [MTLTextureDescriptor
	    texture2DDescriptorWithPixelFormat: format width: W height: H
	    mipmapped: NO];
	id<MTLBuffer> b = [dev newBufferWithLength: ROW * H
	    options: MTLResourceStorageModeShared];
	const MTLSize size = MTLSizeMake(W, H, 1);
	id<MTLCommandBuffer> cb = [queue commandBuffer];
	id<MTLBlitCommandEncoder> be;
	id<MTLComputeCommandEncoder> e;
	id<MTLTexture> t;
	unsigned wrong = 0;

	if (ps == nil)
		return;
	d.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
	d.storageMode = MTLStorageModePrivate;
	t = [dev newTextureWithDescriptor: d];
	for (unsigned y = 0; y < H; y++)
		for (unsigned i = 0; i < W * 4; i++)
			((uint16_t *)((char *)b.contents + y * ROW))[i] =
			    v(i / 4, y, i % 4);
	be = [cb blitCommandEncoder];
	[be copyFromBuffer: b sourceOffset: 0 sourceBytesPerRow: ROW
	    sourceBytesPerImage: ROW * H sourceSize: size toTexture: t
	    destinationSlice: 0 destinationLevel: 0
	    destinationOrigin: MTLOriginMake(0, 0, 0)];
	[be endEncoding];
	e = [cb computeCommandEncoder];
	[e setComputePipelineState: ps];
	[e setTexture: t atIndex: 0];
	[e dispatchThreadgroups: MTLSizeMake((W + 7) / 8, (H + 7) / 8, 1)
	    threadsPerThreadgroup: MTLSizeMake(8, 8, 1)];
	[e endEncoding];
	be = [cb blitCommandEncoder];
	[be copyFromTexture: t sourceSlice: 0 sourceLevel: 0
	    sourceOrigin: MTLOriginMake(0, 0, 0) sourceSize: size toBuffer: b
	    destinationOffset: 0 destinationBytesPerRow: ROW
	    destinationBytesPerImage: ROW * H];
	[be endEncoding];
	[cb commit];
	[cb waitUntilCompleted];
	for (unsigned y = 0; y < H; y++)
		for (unsigned i = 0; i < W * 4; i++)
			wrong += ((uint16_t *)((char *)b.contents +
			    y * ROW))[i] != want(i / 4, y, i % 4);
	expect(wrong == 0, [NSString stringWithFormat: @"%@, a read_write "
	    "texture: %u of %u values wrong", kernel, wrong, W * H * 4]);
}

static uint16_t
half_bits(float f)
{
	__fp16 h = f;
	uint16_t bits;

	memcpy(&bits, &h, 2);
	return (bits);
}

int
main(void)
{
	@autoreleasepool {
		NSError *err = nil;

		setvbuf(stdout, NULL, _IOLBF, 0);
		dev = MTLCreateSystemDefaultDevice();
		if (dev == nil) {
			printf("no Metal device\n");
			return (1);
		}
		queue = [dev newCommandQueue];
		lib = [dev newLibraryWithSource: source options: nil error: &err];
		expect(lib != nil, [NSString stringWithFormat: @"the library (%@)",
		    err.localizedDescription ?: @"no error"]);
		if (lib != nil) {
			memory();
			read_write(@"halves", MTLPixelFormatRGBA16Float,
			    ^(unsigned x, unsigned y, unsigned c) {
				return (half_bits(c == 3 ? 1 : x + y * 2.0f + c));
			}, ^(unsigned x, unsigned y, unsigned c) {
				return (half_bits(c == 3 ? 2 :
				    2 * (x + y * 2.0f + (2 - c))));
			});
			read_write(@"shorts", MTLPixelFormatRGBA16Uint,
			    ^(unsigned x, unsigned y, unsigned c) {
				return ((uint16_t)(x * 800 + y * 3 + c));
			}, ^(unsigned x, unsigned y, unsigned c) {
				return ((uint16_t)(x * 800 + y * 3 + 3 - c +
				    (c == 3 ? 7 : 0)));
			});
		}
		printf("kerneltest: %d/%d passed\n", passed, passed + failed);
		return (failed != 0);
	}
}
