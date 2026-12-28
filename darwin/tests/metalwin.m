/*
 * metalwin: Metal in an AppKit window, a Darwin process on the M5: an
 * NSWindow whose content view is backed by a CAMetalLayer (Darling's
 * QuartzCore; drawables from IndiumKit on the window's Wayland surface,
 * mesa-aurora src/aurora/metal/indium/kit.cpp). A timer renders a frame
 * every 1/60 s: a clear colour that changes with the frame and the
 * tritest triangle (tri_vs + tri_fs_colour), presented with
 * presentDrawable:. Counts drawables handed out, nil drawables and
 * presented handlers; the window stays up SECONDS (for a screenshot: the
 * lower-left half shows the red/green/blue triangle).
 *
 *   --half    drawables of half the view's size in pixels (the surface
 *             scales them up)
 *   --thread  render from a thread started before the window is shown
 *   --nosync  displaySyncEnabled NO
 *
 *   ./metalwin [--half] [--thread] [--nosync] [seconds [tritest.metallib]]
 *   (default 3 seconds)
 */
#import <AppKit/AppKit.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <stdatomic.h>

static int passed, failed;

static void
expect(BOOL ok, const char *what)
{
	printf("%s: %s\n", ok ? "ok" : "FAIL", what);
	fflush(stdout);
	if (ok)
		passed++;
	else
		failed++;
}

@interface MetalView : NSView
@end

@implementation MetalView
- (CALayer *)makeBackingLayer
{
	return [CAMetalLayer layer];
}
@end

int
main(int argc, char **argv)
{
	double seconds = 3;
	/* tritest.metallib in $METAL_RUN_DIR, else the repository's obj/metal-run */
	const char *runDir = getenv("METAL_RUN_DIR");
	NSString *libPath = [(runDir != NULL ? @(runDir) :
	    [[@(argv[0]) stringByDeletingLastPathComponent]
	    stringByAppendingPathComponent: @"../../obj/metal-run"])
	    stringByAppendingPathComponent: @"tritest.metallib"];
	BOOL half = NO, thread = NO, nosync = NO;
	int positional = 0;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--half"))
			half = YES;
		else if (!strcmp(argv[i], "--nosync"))
			nosync = YES;
		else if (!strcmp(argv[i], "--thread"))
			thread = YES;
		else if (positional++ == 0)
			seconds = atof(argv[i]);
		else
			libPath = @(argv[i]);
	}

	@autoreleasepool {
		NSApplication *app = [NSApplication sharedApplication];
		[app setActivationPolicy:NSApplicationActivationPolicyRegular];

		id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
		expect(dev != nil, "MTLCreateSystemDefaultDevice");
		NSError *err = nil;
		id<MTLLibrary> lib = [dev newLibraryWithURL:[NSURL fileURLWithPath:libPath] error:&err];
		expect(lib != nil, "newLibraryWithURL tritest");
		MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
		pd.vertexFunction = [lib newFunctionWithName:@"tri_vs"];
		pd.fragmentFunction = [lib newFunctionWithName:@"tri_fs_colour"];
		pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
		id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
		expect(pso != nil, "render pipeline");
		id<MTLCommandQueue> queue = [dev newCommandQueue];
		if (!dev || !pso)
			return 1;

		NSWindow *win = [[NSWindow alloc]
		    initWithContentRect:NSMakeRect(100, 100, 320, 240)
		    styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
		    backing:NSBackingStoreBuffered defer:NO];
		[win setTitle:@"metalwin"];
		MetalView *view = [[MetalView alloc] initWithFrame:NSMakeRect(0, 0, 320, 240)];
		[view setWantsLayer:YES];
		[win setContentView:view];
		CAMetalLayer *layer = (CAMetalLayer *)[view layer];
		expect([layer isKindOfClass:[CAMetalLayer class]], "the view's layer is a CAMetalLayer");
		layer.device = dev;
		layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
		CGFloat scale = [win backingScaleFactor];
		/* --half: drawables of half the view's size in pixels, which the
		 * window's surface scales up */
		layer.drawableSize = CGSizeMake(320 * scale / (half ? 2 : 1), 240 * scale / (half ? 2 : 1));
		/* --nosync: presents not paced by the display */
		if (nosync)
			layer.displaySyncEnabled = NO;
		printf("  backing scale %g, drawableSize %gx%g%s\n", scale, layer.drawableSize.width,
		    layer.drawableSize.height, thread ? ", rendering on a thread" : "");
		fflush(stdout);

		static atomic_uint frame, drawables, nils, presented, firstOK;
		static atomic_uint mismatched, waitedUs;
		static atomic_bool stop;
		const CGSize want = layer.drawableSize;
		BOOL (^renderOne)(void) = ^BOOL(void) {
			@autoreleasepool {
				CFAbsoluteTime t0 = CFAbsoluteTimeGetCurrent();
				id<CAMetalDrawable> drawable = [layer nextDrawable];
				CFAbsoluteTime t1 = CFAbsoluteTimeGetCurrent();
				atomic_fetch_add(&waitedUs, (unsigned)((t1 - t0) * 1e6));
				unsigned f = atomic_fetch_add(&frame, 1);
				/* METALWIN_TRACE: a timeline of the first frames */
				const BOOL trace = getenv("METALWIN_TRACE") != NULL;
				if (trace && f < 40)
					fprintf(stderr, "  %.3f frame %u: nextDrawable %.1f ms\n", fmod(t1, 100), f, (t1 - t0) * 1e3);
				if (trace && drawable && f < 40)
					[drawable addPresentedHandler:^(id<MTLDrawable> d) {
						fprintf(stderr, "  %.3f frame %u presented\n", fmod(CFAbsoluteTimeGetCurrent(), 100), f);
					}];
				if (!drawable) {
					atomic_fetch_add(&nils, 1);
					return NO;
				}
				if (f == 0)
					atomic_store(&firstOK, 1);
				atomic_fetch_add(&drawables, 1);
				if (drawable.texture.width != want.width || drawable.texture.height != want.height)
					atomic_fetch_add(&mismatched, 1);
				[drawable addPresentedHandler:^(id<MTLDrawable> d) {
					atomic_fetch_add(&presented, 1);
				}];
				MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
				rp.colorAttachments[0].texture = drawable.texture;
				rp.colorAttachments[0].loadAction = MTLLoadActionClear;
				rp.colorAttachments[0].storeAction = MTLStoreActionStore;
				double t = (f % 120) / 120.0;
				rp.colorAttachments[0].clearColor = MTLClearColorMake(0.2 + 0.6 * t, 0.2, 0.8 - 0.6 * t, 1);
				id<MTLCommandBuffer> cb = [queue commandBuffer];
				id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
				[enc setRenderPipelineState:pso];
				[enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
				[enc endEncoding];
				[cb presentDrawable:drawable];
				[cb commit];
				return YES;
			}
		};

		/* --thread: a render thread started before the window is shown, so
		 * its first nextDrawable comes before the window's first render
		 * pass (as a game's render loop) */
		NSThread *renderer = nil;
		if (thread) {
			renderer = [[NSThread alloc] initWithBlock:^{
				while (!atomic_load(&stop)) {
					renderOne();
					usleep(16000);
				}
			}];
			[renderer start];
		}
		[win makeKeyAndOrderFront:nil];
		[app activateIgnoringOtherApps:YES];
		if (!thread) {
			[NSTimer scheduledTimerWithTimeInterval:1.0 / 60 repeats:YES block:^(NSTimer *t) {
				renderOne();
			}];
		}
		[NSTimer scheduledTimerWithTimeInterval:seconds repeats:NO block:^(NSTimer *t) {
			[app stop:nil];
			[app postEvent:[NSEvent otherEventWithType:NSEventTypeApplicationDefined
			    location:NSZeroPoint modifierFlags:0 timestamp:0 windowNumber:0
			    context:nil subtype:0 data1:0 data2:0] atStart:NO];
		}];
		[app run];
		atomic_store(&stop, true);
		usleep(100000);

		printf("  %u frames: %u drawables, %u nil, %u presented, %u of another size; "
		    "nextDrawable took %.1f ms on average\n",
		    atomic_load(&frame), atomic_load(&drawables), atomic_load(&nils),
		    atomic_load(&presented), atomic_load(&mismatched),
		    atomic_load(&frame) ? atomic_load(&waitedUs) / 1000.0 / atomic_load(&frame) : 0.0);
		expect(atomic_load(&drawables) > 0, "drawables from nextDrawable");
		expect(atomic_load(&presented) > 0, "drawables presented");
		expect(atomic_load(&mismatched) == 0, "drawables of drawableSize");
		if (thread)
			expect(atomic_load(&firstOK), "the first nextDrawable, before the window's first render pass");
		[win close];
	}
	printf("metalwin: %d/%d passed\n", passed, passed + failed);
	return failed != 0;
}
