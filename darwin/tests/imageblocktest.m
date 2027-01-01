/*
 * imageblocktest: kernels with an explicit imageblock, an array of textures
 * as an argument, and is_null_texture, on the GPU, with Apple's own shaders:
 * CinematicUtil and Portrait (camera effects) of the macOS in /compat/apple.
 *
 * CinematicUtil has three of its kernels twice, with and without an
 * imageblock, for GPUs that have none.  Both must write the same picture:
 *   copy, convertRGB, convertRGBToYUV against ...NoImage[Bb]locks
 * Portrait's convertRGBAlpha has an optional mask, and
 * guidedFilterApplyUpsamplingCoefficients writes array<texture2d, 2>: those
 * are checked against the numbers worked out here.
 *
 * Build: sh mtltest.sh imageblocktest. Run: ./imageblocktest; a library not
 * yet installed: DYLD_LIBRARY_PATH=(its directory) ./imageblocktest
 * It runs in macOS too (copied into the jail), through darwin-display-host. Only there
 * do function constants work (Indium takes each as 0), which the guided
 * filter's second texture and the transfer functions need.
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define	JAIL	"/compat/apple"
#define	FRAMEWORKS "/System/Library/PrivateFrameworks/"
#define	W	200	/* not a multiple of any threadgroup's size */
#define	H	140

static int passed, failed;
static BOOL in_macos;
static id<MTLDevice> dev;
static id<MTLCommandQueue> queue;

static void
expect(BOOL ok, NSString *what)
{
	printf("%s: %s\n", ok ? "ok" : "FAIL", what.UTF8String);
	if (ok)
		passed++;
	else
		failed++;
}

static id<MTLLibrary>
library(const char *framework)
{
	NSError *err = nil;
	NSString *path = [NSString stringWithFormat: @"%s" FRAMEWORKS
	    "%s.framework/Versions/A/Resources/default.metallib",
	    in_macos ? "" : JAIL, framework];
	id<MTLLibrary> lib = [dev newLibraryWithURL:
	    [NSURL fileURLWithPath: path] error: &err];

	expect(lib != nil, [NSString stringWithFormat: @"%s's library", framework]);
	return (lib);
}

/* NAME's pipeline; its function constants: ints at 0 and 4, a bool at 3 */
static id<MTLComputePipelineState>
pipeline(id<MTLLibrary> lib, NSString *name, int transfer, unsigned mode)
{
	MTLFunctionConstantValues *v = [MTLFunctionConstantValues new];
	id<MTLComputePipelineState> ps = nil;
	id<MTLFunction> fn;
	NSError *err = nil;
	bool no = false;

	[v setConstantValue: &transfer type: MTLDataTypeInt atIndex: 0];
	[v setConstantValue: &no type: MTLDataTypeBool atIndex: 3];
	[v setConstantValue: &mode type: MTLDataTypeUInt atIndex: 4];
	fn = [lib newFunctionWithName: name constantValues: v error: &err];
	if (fn != nil)
		ps = [dev newComputePipelineStateWithFunction: fn error: &err];
	if (ps == nil)
		expect(NO, [NSString stringWithFormat: @"%@: pipeline (%@)", name,
		    err.localizedDescription]);
	return (ps);
}

static id<MTLTexture>
texture(MTLPixelFormat format, unsigned w, unsigned h)
{
	MTLTextureDescriptor *d = [MTLTextureDescriptor
	    texture2DDescriptorWithPixelFormat: format width: w height: h
	    mipmapped: NO];

	d.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
	d.storageMode = MTLStorageModePrivate;
	return ([dev newTextureWithDescriptor: d]);
}

/* T's texels to or from B, rows of 256 bytes' multiples, by the GPU: macOS's
 * paravirtual driver gives the CPU no way to a texture (getBytes crashes) */
static size_t
row_bytes(id<MTLTexture> t, unsigned ncomps)
{
	return ((t.width * ncomps * 4 + 255) / 256 * 256);
}

static void
copy(id<MTLTexture> t, id<MTLBuffer> b, unsigned ncomps, BOOL to_texture)
{
	const size_t row = row_bytes(t, ncomps);
	const MTLSize size = MTLSizeMake(t.width, t.height, 1);
	id<MTLCommandBuffer> cb = [queue commandBuffer];
	id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];

	if (to_texture)
		[e copyFromBuffer: b sourceOffset: 0 sourceBytesPerRow: row
		    sourceBytesPerImage: row * t.height sourceSize: size
		    toTexture: t destinationSlice: 0 destinationLevel: 0
		    destinationOrigin: MTLOriginMake(0, 0, 0)];
	else
		[e copyFromTexture: t sourceSlice: 0 sourceLevel: 0
		    sourceOrigin: MTLOriginMake(0, 0, 0) sourceSize: size
		    toBuffer: b destinationOffset: 0 destinationBytesPerRow: row
		    destinationBytesPerImage: row * t.height];
	[e endEncoding];
	[cb commit];
	[cb waitUntilCompleted];
}

static void
upload(id<MTLTexture> t, const float *p, unsigned ncomps)
{
	const size_t row = row_bytes(t, ncomps), used = t.width * ncomps * 4;
	id<MTLBuffer> b = [dev newBufferWithLength: row * t.height
	    options: MTLResourceStorageModeShared];

	for (unsigned y = 0; y < t.height; y++)
		memcpy((char *)b.contents + y * row, (const char *)p + y * used,
		    used);
	copy(t, b, ncomps, YES);
}

/* a texture of 32-bit floats; each texel from F */
static id<MTLTexture>
filled(void (^f)(unsigned x, unsigned y, float *rgba))
{
	id<MTLTexture> t = texture(MTLPixelFormatRGBA32Float, W, H);
	float *p = calloc(W * H, 16);

	for (unsigned y = 0; y < H; y++)
		for (unsigned x = 0; x < W; x++)
			f(x, y, p + (y * W + x) * 4);
	upload(t, p, 4);
	free(p);
	return (t);
}

/* NCOMPS floats a texel, what was there before marked with -7 */
static id<MTLTexture>
target(unsigned ncomps, unsigned w, unsigned h)
{
	id<MTLTexture> t = texture(ncomps == 4 ? MTLPixelFormatRGBA32Float :
	    ncomps == 2 ? MTLPixelFormatRG32Float : MTLPixelFormatR32Float, w, h);
	float *p = malloc(w * h * ncomps * 4);

	for (unsigned i = 0; i < w * h * ncomps; i++)
		p[i] = -7;
	upload(t, p, ncomps);
	free(p);
	return (t);
}

static float *
contents(id<MTLTexture> t, unsigned ncomps)
{
	const size_t row = row_bytes(t, ncomps), used = t.width * ncomps * 4;
	float *p = malloc(used * t.height);
	id<MTLBuffer> b = [dev newBufferWithLength: row * t.height
	    options: MTLResourceStorageModeShared];

	copy(t, b, ncomps, NO);
	for (unsigned y = 0; y < t.height; y++)
		memcpy((char *)p + y * used, (char *)b.contents + y * row, used);
	return (p);
}

static void
dispatch(id<MTLComputePipelineState> ps, NSArray *textures, unsigned group_w,
    unsigned group_h, void (^set)(id<MTLComputeCommandEncoder>))
{
	id<MTLCommandBuffer> cb = [queue commandBuffer];
	id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];

	[e setComputePipelineState: ps];
	for (unsigned i = 0; i < textures.count; i++)
		if (textures[i] != [NSNull null])
			[e setTexture: textures[i] atIndex: i];
	if (set != nil)
		set(e);
	/* whole threadgroups, past the picture's edges */
	[e dispatchThreadgroups: MTLSizeMake((W + group_w - 1) / group_w,
	    (H + group_h - 1) / group_h, 1)
	    threadsPerThreadgroup: MTLSizeMake(group_w, group_h, 1)];
	[e endEncoding];
	[cb commit];
	[cb waitUntilCompleted];
}

/* texels of A and B that differ by more than EPS, and those never written */
static void
compare(NSString *what, id<MTLTexture> a, id<MTLTexture> b, unsigned ncomps)
{
	float *pa = contents(a, ncomps), *pb = contents(b, ncomps);
	const unsigned n = a.width * a.height * ncomps;
	unsigned differ = 0, unwritten = 0;

	for (unsigned i = 0; i < n; i++) {
		differ += !(fabsf(pa[i] - pb[i]) < 1e-3);
		unwritten += pa[i] == -7 || pb[i] == -7;
	}
	expect(differ == 0 && unwritten == 0, [NSString stringWithFormat:
	    @"%@: %u of %u values differ, %u not written", what, differ, n,
	    unwritten]);
	free(pa);
	free(pb);
}

static void
pairs(id<MTLLibrary> lib, id<MTLTexture> in)
{
	static const unsigned groups[][2] = {
		{ 32, 32 }, { 16, 16 }, { 32, 8 }, { 8, 4 }
	};
	static NSString *const names[][2] = {
		{ @"copy", @"copyNoImageblocks" },
		{ @"convertRGB", @"convertRGBNoImageBlocks" },
	};
	/* three half4 columns, and a {short2, short2} of offsets */
	static const __fp16 matrix[12] = {
		0.25, -0.125, 0.5, 0, 0.5, -0.25, -0.375, 0, 0.125, 0.5, -0.125, 0
	};
	static const int16_t offsets[4] = { 0, 0, 0, 0 };
	static const uint8_t half_size[2] = { 1, 1 };

	for (unsigned g = 0; g < 4; g++) {
		const unsigned w = groups[g][0], h = groups[g][1];
		void (^zeros)(id<MTLComputeCommandEncoder>) =
		    ^(id<MTLComputeCommandEncoder> e) {
			[e setBytes: offsets length: sizeof(offsets) atIndex: 0];
		};
		void (^yuv)(id<MTLComputeCommandEncoder>) =
		    ^(id<MTLComputeCommandEncoder> e) {
			[e setBytes: matrix length: sizeof(matrix) atIndex: 0];
			[e setBytes: half_size length: sizeof(half_size) atIndex: 1];
			[e setBytes: offsets length: sizeof(offsets) atIndex: 2];
		};

		for (unsigned k = 0; k < 2; k++) {
			id<MTLTexture> out[2];

			for (unsigned v = 0; v < 2; v++) {
				out[v] = target(4, W, H);
				dispatch(pipeline(lib, names[k][v], 1, 0),
				    @[in, out[v]], w, h, zeros);
			}
			compare([NSString stringWithFormat: @"%@, groups of %ux%u",
			    names[k][0], w, h], out[0], out[1], 4);
		}

		id<MTLTexture> y[2], c[2];

		for (unsigned v = 0; v < 2; v++) {
			y[v] = target(1, W, H);
			c[v] = target(2, W / 2, H / 2);
			dispatch(pipeline(lib, v == 0 ? @"convertRGBToYUV" :
			    @"convertRGBToYUVNoImageBlocks", 0, 0),
			    @[in, y[v], c[v]], w, h, yuv);
		}
		compare([NSString stringWithFormat:
		    @"convertRGBToYUV, groups of %ux%u: luma", w, h], y[0], y[1], 1);
		compare([NSString stringWithFormat:
		    @"convertRGBToYUV, groups of %ux%u: chroma", w, h], c[0], c[1], 2);
	}
}

/* without a mask the picture as it is; with one, rgb / a * min(a, mask.a) */
static void
alpha(id<MTLLibrary> lib, id<MTLTexture> in)
{
	id<MTLComputePipelineState> ps = pipeline(lib, @"convertRGBAlpha", 0, 0);
	id<MTLTexture> mask = filled(^(unsigned x, unsigned y, float *p) {
		p[0] = p[1] = p[2] = 0;
		p[3] = (x + y) % 5 * 0.25f;
	});
	id<MTLTexture> masked = filled(^(unsigned x, unsigned y, float *p) {
		const float a = 0.25f + (x % 4) * 0.25f, m = (x + y) % 5 * 0.25f;

		p[0] = x / 256.0f / a * fminf(a, m);
		p[1] = y / 256.0f / a * fminf(a, m);
		p[2] = (x ^ y) / 256.0f / a * fminf(a, m);
		p[3] = fminf(a, m);
	});
	id<MTLTexture> out = target(4, W, H);

	if (ps == nil)
		return;
	dispatch(ps, @[in, [NSNull null], out], 32, 32, nil);
	compare(@"convertRGBAlpha without a mask", out, in, 4);
	out = target(4, W, H);
	dispatch(ps, @[in, mask, out], 32, 32, nil);
	compare(@"convertRGBAlpha with a mask", out, masked, 4);
}

/* a read_write texture's alpha replaced by another's red */
static void
compose(id<MTLLibrary> lib)
{
	id<MTLComputePipelineState> ps = pipeline(lib, @"composeRGBA", 0, 0);
	id<MTLTexture> t = filled(^(unsigned x, unsigned y, float *p) {
		p[0] = x; p[1] = y; p[2] = x + y; p[3] = 1;
	});
	id<MTLTexture> a = filled(^(unsigned x, unsigned y, float *p) {
		p[0] = (x * 3 + y) % 9 * 0.125f; p[1] = p[2] = p[3] = 5;
	});
	id<MTLTexture> want = filled(^(unsigned x, unsigned y, float *p) {
		p[0] = x; p[1] = y; p[2] = x + y;
		p[3] = (x * 3 + y) % 9 * 0.125f;
	});

	if (ps == nil)
		return;
	dispatch(ps, @[t, a], 32, 32, nil);
	compare(@"composeRGBA", t, want, 4);
}

/* out[i] = clamp(dot(guide * multiplier, coeff.rgb) + coeff.a + offset[i]) */
static void
guided(id<MTLLibrary> lib, id<MTLTexture> in)
{
	id<MTLComputePipelineState> ps = pipeline(lib,
	    @"guidedFilterApplyUpsamplingCoefficients", 0, 2);
	id<MTLTexture> coeff = filled(^(unsigned x, unsigned y, float *p) {
		p[0] = 0.5f; p[1] = 0.25f; p[2] = 0.125f; p[3] = 0.0625f;
	});
	id<MTLTexture> out[2] = { target(1, W, H), target(1, W, H) };
	static const float multiplier = 0.5f;
	static const float modifier[2][3] = {
		{ 0.125f, 0.2f, 0.4f }, { -0.0625f, 0, 1 }
	};

	if (ps == nil)
		return;
	dispatch(ps, @[in, coeff, out[0], out[1]], 32, 32,
	    ^(id<MTLComputeCommandEncoder> e) {
		[e setBytes: &multiplier length: 4 atIndex: 0];
		[e setBytes: modifier length: sizeof(modifier) atIndex: 1];
	});
	if (!in_macos) {
		/* mode 0: the first texture only, neither moved nor clamped */
		float *p = contents(out[0], 1);
		unsigned wrong = 0;

		for (unsigned i = 0; i < W * H; i++) {
			const unsigned x = i % W, y = i / W;

			wrong += !(fabsf(p[i] - (0.5f * (x * 0.5f + y * 0.25f +
			    (x ^ y) * 0.125f) / 256 + 0.0625f)) < 2e-3);
		}
		expect(wrong == 0, [NSString stringWithFormat:
		    @"guidedFilterApplyUpsamplingCoefficients, mode 0: %u of %u "
		    "values wrong", wrong, W * H]);
		free(p);
		return;
	}
	for (unsigned i = 0; i < 2; i++) {
		float *p = contents(out[i], 1);
		unsigned wrong = 0;

		for (unsigned y = 0; y < H; y++)
			for (unsigned x = 0; x < W; x++) {
				const float v = 0.5f * (x * 0.5f + y * 0.25f +
				    (x ^ y) * 0.125f) / 256 + 0.0625f +
				    modifier[i][0];
				const float e = fminf(fmaxf(v, modifier[i][1]),
				    modifier[i][2]);

				wrong += !(fabsf(p[y * W + x] - e) < 2e-3);
			}
		expect(wrong == 0, [NSString stringWithFormat:
		    @"guidedFilterApplyUpsamplingCoefficients: texture %u of the "
		    "array: %u of %u values wrong", i, wrong, W * H]);
		free(p);
	}
}

int
main(void)
{
	@autoreleasepool {
		id<MTLLibrary> cine, portrait;
		id<MTLTexture> in;

		setvbuf(stdout, NULL, _IOLBF, 0);
		in_macos = access(JAIL FRAMEWORKS, F_OK) != 0;
		dev = MTLCreateSystemDefaultDevice();
		if (dev == nil) {
			printf("no Metal device\n");
			return (1);
		}
		queue = [dev newCommandQueue];
		cine = library("CinematicUtil");
		portrait = library("Portrait");
		in = filled(^(unsigned x, unsigned y, float *p) {
			p[0] = x / 256.0f;
			p[1] = y / 256.0f;
			p[2] = (x ^ y) / 256.0f;
			p[3] = 0.25f + (x % 4) * 0.25f;
		});
		if (cine != nil) {
			pairs(cine, in);
			guided(cine, in);
			compose(cine);
		}
		if (portrait != nil)
			alpha(portrait, in);
		printf("imageblocktest: %d/%d passed\n", passed, passed + failed);
		return (failed != 0);
	}
}
