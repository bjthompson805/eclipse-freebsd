/*
 * halftest: half-float multiplies with negated operands, on Indium (the
 * M5's native instruction encoder): a kernel computes them for a grid of
 * values read as halves from a texture, the CPU checks each.
 *
 * It does NOT reach the form that prompted it: "hmul" with a negated
 * source register, which CoreAnimation's glass_background shaders have
 * and the encoder refused (now the modifier-bearing multiply narrowed to
 * a half, agx3_pack_binary.c).  The compiler moves the negation out of
 * every multiply written here (AGX_MESA_DEBUG=shaders shows plain hmul).
 *
 * Build: sh halftest.sh.  Run: ./halftest
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <math.h>
#include <stdio.h>

#define	N	64

/* the half of a float that a half holds exactly (small multiples of 1/8) */
static uint16_t
half_of(float f)
{
	uint16_t sign = f < 0 ? 0x8000 : 0;
	int e;
	float m;

	if (f == 0)
		return (0);
	m = frexpf(fabsf(f), &e);		/* m in [0.5, 1) */
	return (sign | (uint16_t)((e - 1 + 15) << 10) |
	    ((uint16_t)(m * 2048) & 0x3ff));
}

int
main(void)
{
	@autoreleasepool {
	id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
	id<MTLCommandQueue> q = [dev newCommandQueue];
	NSError *err = nil;
	/* p.x and p.y select a and b; r = -a * b, g = a * -b, b = -a * -b,
	 * all on halves, kept from folding by coming from the thread's
	 * position */
	id<MTLLibrary> lib = [dev newLibraryWithSource:
	    @"#include <metal_stdlib>\nusing namespace metal;\n"
	    "kernel void hm(texture2d<float, access::write> t [[texture(0)]],"
	    " texture2d<half, access::read> s [[texture(1)]],"
	    " uint2 p [[thread_position_in_grid]]) {\n"
	    "  half4 h = s.read(p);\n"
	    "  half na = -h.x;\n"		/* used thrice: stays a modifier */
	    /* floor: a negation can't be moved out through it */
	    "  half r = floor(na * h.y);\n"
	    "  half g = floor(h.y * na);\n"
	    "  half c = floor(na * -h.y);\n"
	    "  half d = floor(na * h.z);\n"
	    "  t.write(float4(float(r), float(g), float(c), float(d)), p);\n"
	    "}\n" options:nil error:&err];
	id<MTLComputePipelineState> cp = lib == nil ? nil :
	    [dev newComputePipelineStateWithFunction:
	    [lib newFunctionWithName:@"hm"] error:&err];
	MTLTextureDescriptor *td = [MTLTextureDescriptor
	    texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float
	    width:N height:N mipmapped:NO];
	id<MTLTexture> t, s;
	id<MTLCommandBuffer> cb;
	id<MTLComputeCommandEncoder> e;
	static float out[N * N * 4];
	unsigned x, y, bad = 0;

	setvbuf(stdout, NULL, _IONBF, 0);
	if (cp == nil) {
		printf("FAIL: the kernel is not built: %s\nhalftest: 0/2 "
		    "passed\n", err.localizedDescription.UTF8String);
		return (1);
	}
	printf("ok: a kernel with negated half multiplies is built\n");
	td.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
	td.storageMode = MTLStorageModeShared;
	t = [dev newTextureWithDescriptor:td];
	/* the operands, as halves: a in x, b in y, 1.5 in z */
	{
		MTLTextureDescriptor *sd = [MTLTextureDescriptor
		    texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
		    width:N height:N mipmapped:NO];
		static uint16_t in[N * N * 4];

		sd.usage = MTLTextureUsageShaderRead;
		sd.storageMode = MTLStorageModeShared;
		for (y = 0; y < N; y++)
			for (x = 0; x < N; x++) {
				uint16_t *i = &in[(y * N + x) * 4];

				i[0] = half_of(x * 0.125f - 3.0f);
				i[1] = half_of(y * 0.25f - 7.0f);
				i[2] = half_of(1.5f);
				i[3] = half_of(1.0f);
			}
		s = [dev newTextureWithDescriptor:sd];
		[s replaceRegion:MTLRegionMake2D(0, 0, N, N) mipmapLevel:0
		    withBytes:in bytesPerRow:N * 8];
	}
	cb = [q commandBuffer];
	e = [cb computeCommandEncoder];
	[e setComputePipelineState:cp];
	[e setTexture:t atIndex:0];
	[e setTexture:s atIndex:1];
	[e dispatchThreads:MTLSizeMake(N, N, 1)
	    threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
	[e endEncoding];
	[cb commit];
	[cb waitUntilCompleted];
	[t getBytes:out bytesPerRow:N * 16 fromRegion:MTLRegionMake2D(0, 0, N,
	    N) mipmapLevel:0];
	for (y = 0; y < N; y++)
		for (x = 0; x < N; x++) {
			/* a and b are exact in a half, and so is a * b */
			float a = x * 0.125f - 3.0f, b = y * 0.25f - 7.0f;
			const float *o = &out[(y * N + x) * 4];

			if (o[0] != floorf(-a * b) || o[1] != floorf(-a * b) ||
			    o[2] != floorf(a * b) || o[3] != floorf(-a * 1.5f)) {
				if (bad++ < 4)
					printf("  a %g b %g: %g %g %g %g\n", a, b,
					    o[0], o[1], o[2], o[3]);
			}
		}
	printf("%s: -a * b, a * -b, -a * -b and a * b on halves, %u of %u "
	    "wrong\nhalftest: %d/2 passed\n", bad == 0 ? "ok" : "FAIL", bad,
	    N * N, bad == 0 ? 2 : 1);
	return (bad != 0);
	}
}
