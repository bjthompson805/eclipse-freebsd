/*
 * rbprobe DIR: RenderBox's primitive_image pipeline that drew FaceTime's
 * icon wrong (pass 24, draw 17: vhe2ab2a7ba2dheja4 + fhe2ab2a7ba2dheja4,
 * the metallibs darwin-display-host's watch wrote, in DIR) run alone through Indium
 * with that draw's 244-byte RB::Shader::Globals.  The source is a 960x448
 * RGBA16Float whose texel (x, y) holds (x / 1024, y / 1024, 0.5, 1), so a
 * pixel's colour says which texel it sampled; the target is 224x224
 * RGBA16Float, cleared to (0, 0, 0, 0).  The vertex function maps the unit
 * quad onto the target's 212x212 corner and image_coord onto the source's
 * 214x214 corner (clamped by the fragment function), so pixel (x, y) should
 * read texel (x + 1, y + 1) or so.  Prints pixels and the texel each read.
 * Build (in darwin/tests): ROOT=$(cd ../.. && pwd); . ../../tools/env.sh;
 *   clang19 -target arm64-apple-macos11 -isysroot $DARLING_SDK -fobjc-arc -O1
 *     -F$DARLING_SDK/System/Library/Frameworks/CoreServices.framework/Frameworks
 *     -F$DARLING_SDK/System/Library/Frameworks/ApplicationServices.framework/Frameworks
 *     -c rbprobe.m
 *   ld64.lld19 -arch arm64 -platform_version macos 11.0 11.0
 *     -syslibroot $DARLING_ROOT -F$DARLING_ROOT/System/Library/Frameworks
 *     -o rbprobe rbprobe.o -framework Metal -framework Foundation -lSystem -lobjc
 * Run in /compat/darling/private/tmp/rb (the watch's metallibs next to it):
 * ./rbprobe .   Env switches (each a variant of the real pass): STALE,
 * LINEAR, OFFSET [NODECOY], BLEND=min, PRIME, DECOY=NAME [DECOYV=LIB:FUNC],
 * INDEXED, REBIND.
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <string.h>

/* draw 17's globals (darwin-display-host's dump of fragment buffer 0) */
static const uint32_t globals[61] = {
	0x3ff24925, 0x80000000, 0, 0xbff24925, 0xbf800000, 0x3f800000,
	0x80000000, 0xc500e874,
	0x74, 0, 0, 0, 0, 0x3f800000, 0x3f800000, 0,
	0x3f800000, 0x41000000, 0, 0, 0x3c00, 0x3deeeeef, 0x80000000, 0,
	0xbe800000, 0x3df11111, 0x3e812492, 0x3c003c00, 0x3c003c00, 0x3a088888,
	0x3a924925, 0x3e63bbba,
	0x3ef40001, 0, 0, 0, 0, 0, 0, 0,
	0x10000, 0x11, 0, 0, 0, 0, 0, 0,
};

static float
h2f(uint16_t h)
{
	return (float)*(__fp16 *)&h;
}

int
main(int argc, char **argv)
{
	NSString *dir = argc > 1 ? @(argv[1]) : @".";
	id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
	NSError *err = nil;
	id<MTLLibrary> vl = [dev newLibraryWithURL: [NSURL fileURLWithPath:
	    [dir stringByAppendingPathComponent: @"vhe2ab2a7ba2dheja4.metallib"]] error: &err];
	id<MTLLibrary> fl = [dev newLibraryWithURL: [NSURL fileURLWithPath:
	    [dir stringByAppendingPathComponent: @"fhe2ab2a7ba2dheja4.metallib"]] error: &err];
	if (!vl || !fl) {
		printf("libraries: %s\n", err.localizedDescription.UTF8String);
		return 1;
	}
	/* PRIME=1: first a pipeline of every other vNAME/fNAME pair in DIR (as
	 * the host makes RenderBox's many variants before this one), to see
	 * whether one compiled or linked before changes this one */
	if (getenv("PRIME") != NULL) {
		unsigned made = 0;

		for (NSString *fn in [[NSFileManager defaultManager]
		    contentsOfDirectoryAtPath: dir error: nil]) {
			if (![fn hasPrefix: @"v"] || ![fn hasSuffix: @".metallib"] ||
			    [fn isEqual: @"vhe2ab2a7ba2dheja4.metallib"])
				continue;
			NSString *vn = [fn stringByDeletingPathExtension];
			NSString *fname = [@"f" stringByAppendingString: [vn substringFromIndex: 1]];
			id<MTLLibrary> a = [dev newLibraryWithURL: [NSURL fileURLWithPath:
			    [dir stringByAppendingPathComponent: fn]] error: nil];
			id<MTLLibrary> b = [dev newLibraryWithURL: [NSURL fileURLWithPath:
			    [dir stringByAppendingPathComponent:
			    [fname stringByAppendingPathExtension: @"metallib"]]] error: nil];
			if (!a || !b)
				continue;
			MTLRenderPipelineDescriptor *q = [MTLRenderPipelineDescriptor new];
			q.vertexFunction = [a newFunctionWithName: vn];
			q.fragmentFunction = [b newFunctionWithName: fname];
			q.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
			q.colorAttachments[1].pixelFormat = MTLPixelFormatRG16Float;
			if (q.vertexFunction && q.fragmentFunction &&
			    [dev newRenderPipelineStateWithDescriptor: q error: nil])
				made++;
		}
		printf("primed: %u pipelines made first\n", made);
	}
	MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
	pd.vertexFunction = [vl newFunctionWithName: @"vhe2ab2a7ba2dheja4"];
	pd.fragmentFunction = [fl newFunctionWithName: @"fhe2ab2a7ba2dheja4"];
	pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
	pd.colorAttachments[1].pixelFormat = MTLPixelFormatRG16Float;
	/* BLEND=min: colour 0 blended as the real pipeline is (One, One, Min
	 * for both), over a target cleared to white: min(src, 1) = src */
	const bool bmin = getenv("BLEND") != NULL;
	if (bmin) {
		MTLRenderPipelineColorAttachmentDescriptor *c = pd.colorAttachments[0];
		c.blendingEnabled = YES;
		c.sourceRGBBlendFactor = c.destinationRGBBlendFactor = MTLBlendFactorOne;
		c.sourceAlphaBlendFactor = c.destinationAlphaBlendFactor = MTLBlendFactorOne;
		c.rgbBlendOperation = c.alphaBlendOperation = MTLBlendOperationMin;
	}
	printf("colour 0 blending: %s\n", bmin ? "min" : "off");
	id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor: pd error: &err];
	if (!pso) {
		printf("pipeline: %s\n", err.localizedDescription.UTF8String);
		return 1;
	}

	const unsigned SW = 960, SH = 448, T = 224;
	MTLTextureDescriptor *td = [MTLTextureDescriptor
	    texture2DDescriptorWithPixelFormat: MTLPixelFormatRGBA16Float width: SW height: SH mipmapped: NO];
	td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
	td.storageMode = MTLStorageModeShared;
	/* LINEAR=1: the source a linear texture on a buffer, as darwin-display-host
	 * makes the guest's textures (its memory, 7680 bytes a row) */
	id<MTLBuffer> sbuf = getenv("LINEAR") ? [dev newBufferWithLength: SW * SH * 8
	    options: MTLResourceStorageModeShared] : nil;
	id<MTLTexture> src = sbuf ? [sbuf newTextureWithDescriptor: td offset: 0
	    bytesPerRow: SW * 8] : [dev newTextureWithDescriptor: td];
	printf("source: %s\n", sbuf ? "linear, on a buffer" : "its own");
	__fp16 *s = calloc(SW * SH * 4, 2);
	for (unsigned y = 0; y < SH; y++)
		for (unsigned x = 0; x < SW; x++) {
			__fp16 *p = s + 4 * (y * SW + x);
			p[0] = x / 1024.0f; p[1] = y / 1024.0f; p[2] = 0.5f; p[3] = 1;
		}
	[src replaceRegion: MTLRegionMake2D(0, 0, SW, SH) mipmapLevel: 0 withBytes: s bytesPerRow: SW * 8];

	td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat: MTLPixelFormatRGBA16Float
	    width: T height: T mipmapped: NO];
	td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
	td.storageMode = MTLStorageModeShared;
	id<MTLTexture> dst = [dev newTextureWithDescriptor: td];
	td.pixelFormat = MTLPixelFormatRG16Float;
	td.storageMode = MTLStorageModePrivate;
	id<MTLTexture> cov = [dev newTextureWithDescriptor: td];

	/* the watch's sampler 0x39: nearest, clamp to edge, normalized */
	MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
	id<MTLSamplerState> ss = [dev newSamplerStateWithDescriptor: sd];

	/* STALE=1: first a pass that samples src into another target, then a
	 * pass that clears src (as a render target) to (0.25, 0.75, 0.5, 1),
	 * then the checked pass: it must read the clear colour everywhere,
	 * not the pattern a texture cache may still hold */
	const bool stale = getenv("STALE") != NULL;
	td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat: MTLPixelFormatRGBA16Float
	    width: T height: T mipmapped: NO];
	td.usage = MTLTextureUsageRenderTarget;
	id<MTLTexture> dst0 = [dev newTextureWithDescriptor: td];
	id<MTLCommandBuffer> cb = [[dev newCommandQueue] commandBuffer];
	for (int step = stale ? 0 : 2; step < 3; step++) {
		MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
		if (step == 1) {
			rp.colorAttachments[0].texture = src;
			rp.colorAttachments[0].loadAction = MTLLoadActionClear;
			rp.colorAttachments[0].storeAction = MTLStoreActionStore;
			rp.colorAttachments[0].clearColor = MTLClearColorMake(0.25, 0.75, 0.5, 1);
			[[cb renderCommandEncoderWithDescriptor: rp] endEncoding];
			continue;
		}
		rp.colorAttachments[0].texture = step == 0 ? dst0 : dst;
		rp.colorAttachments[0].loadAction = MTLLoadActionClear;
		rp.colorAttachments[0].storeAction = MTLStoreActionStore;
		rp.colorAttachments[0].clearColor = bmin ? MTLClearColorMake(1, 1, 1, 1) :
		    MTLClearColorMake(0, 0, 0, 0);
		rp.colorAttachments[1].texture = cov;
		rp.colorAttachments[1].loadAction = MTLLoadActionDontCare;
		rp.colorAttachments[1].storeAction = MTLStoreActionDontCare;
		id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor: rp];
		/* DECOY=NAME: first a draw with the pipeline of vNAME/fNAME in
		 * DIR (the real pass switches pipelines between draws), then
		 * this one's, which covers it */
		if (getenv("DECOY") != NULL && step == 2) {
			NSString *n = @(getenv("DECOY"));
			NSString *vn = [@"v" stringByAppendingString: n];
			NSString *fname = [@"f" stringByAppendingString: n];
			id<MTLLibrary> a = [dev newLibraryWithURL: [NSURL fileURLWithPath:
			    [dir stringByAppendingPathComponent: [vn stringByAppendingPathExtension: @"metallib"]]] error: nil];
			id<MTLLibrary> b = [dev newLibraryWithURL: [NSURL fileURLWithPath:
			    [dir stringByAppendingPathComponent: [fname stringByAppendingPathExtension: @"metallib"]]] error: nil];
			MTLRenderPipelineDescriptor *q = [MTLRenderPipelineDescriptor new];
			q.vertexFunction = [a newFunctionWithName: vn];
			/* DECOYV=LIB:FUNC: its vertex function from another
			 * library (draw 16's, RenderBox's default.metallib
			 * plane__vertex) */
			if (getenv("DECOYV") != NULL) {
				NSArray *lv = [@(getenv("DECOYV")) componentsSeparatedByString: @":"];
				id<MTLLibrary> c = [dev newLibraryWithURL: [NSURL fileURLWithPath:
				    lv[0]] error: &err];
				q.vertexFunction = [c newFunctionWithName: lv[1]];
				printf("decoy vertex function %s: %s\n", [lv[1] UTF8String],
				    q.vertexFunction ? "found" : "NOT found");
			}
			q.fragmentFunction = [b newFunctionWithName: fname];
			q.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
			q.colorAttachments[1].pixelFormat = MTLPixelFormatRG16Float;
			id<MTLRenderPipelineState> dp = q.vertexFunction && q.fragmentFunction ?
			    [dev newRenderPipelineStateWithDescriptor: q error: &err] : nil;
			printf("decoy %s: %s\n", n.UTF8String, dp ? "drawn first" :
			    err.localizedDescription.UTF8String ?: "no functions");
			if (dp) {
				[enc setRenderPipelineState: dp];
				[enc setVertexBytes: globals length: 244 atIndex: 0];
				[enc setFragmentBytes: globals length: 244 atIndex: 0];
				[enc setFragmentTexture: src atIndex: 0];
				[enc setFragmentSamplerState: ss atIndex: 0];
				[enc drawPrimitives: MTLPrimitiveTypeTriangleStrip
				    vertexStart: 0 vertexCount: 4];
			}
		}
		[enc setRenderPipelineState: pso];
		/* REBIND=1: as the real pass binds texture 0: src for a draw,
		 * then three other textures (each a solid colour) for a draw
		 * each, then src again for the checked draw */
		if (getenv("REBIND") != NULL && step == 2) {
			[enc setVertexBytes: globals length: 244 atIndex: 0];
			[enc setFragmentBytes: globals length: 244 atIndex: 0];
			[enc setFragmentSamplerState: ss atIndex: 0];
			[enc setFragmentTexture: src atIndex: 0];
			[enc drawPrimitives: MTLPrimitiveTypeTriangleStrip vertexStart: 0
			    vertexCount: 4];
			for (int k = 0; k < 3; k++) {
				MTLTextureDescriptor *od = [MTLTextureDescriptor
				    texture2DDescriptorWithPixelFormat: MTLPixelFormatRGBA16Float
				    width: 64 height: 64 mipmapped: NO];
				od.usage = MTLTextureUsageShaderRead;
				id<MTLTexture> o = [dev newTextureWithDescriptor: od];
				__fp16 *q = calloc(64 * 64 * 4, 2);
				for (unsigned j = 0; j < 64 * 64; j++) {
					q[4 * j] = 0.9f; q[4 * j + 1] = 0.1f * (k + 1);
					q[4 * j + 2] = 0.9f; q[4 * j + 3] = 1;
				}
				[o replaceRegion: MTLRegionMake2D(0, 0, 64, 64) mipmapLevel: 0
				    withBytes: q bytesPerRow: 64 * 8];
				free(q);
				[enc setFragmentTexture: o atIndex: 0];
				[enc drawPrimitives: MTLPrimitiveTypeTriangleStrip
				    vertexStart: 0 vertexCount: 4];
			}
			printf("rebind: src, 3 others, src again\n");
		}
		[enc setFragmentTexture: src atIndex: 0];
		[enc setFragmentSamplerState: ss atIndex: 0];
		if (getenv("OFFSET") != NULL && step == 2) {
			/* OFFSET=1: as darwin-display-host replays the pass, one big buffer:
			 * a decoy at 0x4d00 (draw 17's globals with ImageStretch
			 * zeroed, words 21-26) bound and drawn first, then both
			 * stages moved to 0x4e00 (the real globals) with
			 * set*BufferOffset.  Reading the decoy gives one colour. */
			id<MTLBuffer> gb = [dev newBufferWithLength: 0x10000
			    options: MTLResourceStorageModeShared];
			uint32_t *d = (uint32_t *)((char *)gb.contents + 0x4d00);
			memcpy(d, globals, 244);
			memset(d + 21, 0, 6 * 4);
			memcpy((char *)gb.contents + 0x4e00, globals, 244);
			[enc setVertexBuffer: gb offset: 0x4d00 atIndex: 0];
			[enc setFragmentBuffer: gb offset: 0x4d00 atIndex: 0];
			if (getenv("NODECOY") == NULL)
				[enc drawPrimitives: MTLPrimitiveTypeTriangleStrip
				    vertexStart: 0 vertexCount: 4];
			[enc setVertexBufferOffset: 0x4e00 atIndex: 0];
			[enc setFragmentBufferOffset: 0x4e00 atIndex: 0];
		} else {
			[enc setVertexBytes: globals length: 244 atIndex: 0];
			[enc setFragmentBytes: globals length: 244 atIndex: 0];
		}
		if (getenv("INDEXED") != NULL) {
			/* INDEXED=1: as the real draw, a strip of indices 1 0 2 3
			 * (uint16) at 0x200 of RenderBox's index buffer */
			id<MTLBuffer> ib = [dev newBufferWithLength: 0x1000
			    options: MTLResourceStorageModeShared];
			static const uint16_t ix[4] = { 1, 0, 2, 3 };
			memcpy((char *)ib.contents + 0x200, ix, sizeof(ix));
			[enc drawIndexedPrimitives: MTLPrimitiveTypeTriangleStrip indexCount: 4
			    indexType: MTLIndexTypeUInt16 indexBuffer: ib indexBufferOffset: 0x200];
		} else
			[enc drawPrimitives: MTLPrimitiveTypeTriangleStrip vertexStart: 0
			    vertexCount: 4];
		[enc endEncoding];
	}
	[cb commit];
	[cb waitUntilCompleted];
	printf("status %ld\n", (long)cb.status);

	uint16_t *o = calloc(T * T * 4, 2);
	[dst getBytes: o bytesPerRow: T * 8 fromRegion: MTLRegionMake2D(0, 0, T, T) mipmapLevel: 0];
	static const unsigned pts[][2] = { {0, 0}, {5, 5}, {50, 50}, {100, 100}, {100, 20},
	    {20, 200}, {200, 200}, {211, 211}, {215, 100} };
	unsigned bad = 0;
	for (unsigned i = 0; i < sizeof(pts) / sizeof(pts[0]); i++) {
		const uint16_t *p = o + 4 * (pts[i][1] * T + pts[i][0]);
		printf("(%3u,%3u): %.4f %.4f %.4f %.4f -> texel (%.1f, %.1f)\n",
		    pts[i][0], pts[i][1], h2f(p[0]), h2f(p[1]), h2f(p[2]), h2f(p[3]),
		    h2f(p[0]) * 1024, h2f(p[1]) * 1024);
	}
	for (unsigned y = 0; y < 211; y++)
		for (unsigned x = 0; x < 211; x++) {
			const uint16_t *p = o + 4 * (y * T + x);
			float tx = h2f(p[0]) * 1024, ty = h2f(p[1]) * 1024;
			bool b = fabsf(tx - x) > 2.5f || fabsf(ty - y) > 2.5f || h2f(p[3]) != 1;
			if (b && bad++ < 4)
				printf("wrong: (%u,%u) read (%.2f, %.2f) alpha %.3f\n",
				    x, y, tx, ty, h2f(p[3]));
		}
	printf("%u of %u pixels read the wrong texel\n", bad, 211 * 211);
	return bad != 0;
}
