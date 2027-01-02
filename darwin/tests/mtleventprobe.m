/*
 * mtleventprobe: the kernel commands a command buffer holds for signalling
 * and waiting for events (types, arguments), as IOGPU's own encoders fill
 * them in for an MTLSharedEvent and an MTLEvent.  darwin_pvgpu.c and
 * darwin-display-host read them; run this again after a macOS update.
 *
 * Build:	sh foundtest.sh mtleventprobe
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#include <stdio.h>

static void
show(id e, const char *sel, int nargs)
{
	SEL s = sel_registerName(sel);
	uint32_t a[8];
	uint32_t type;

	memset(a, 0xee, sizeof(a));
	if (![e respondsToSelector: s]) {
		printf("  %-64s no\n", sel);
		return;
	}
	IMP f = [e methodForSelector: s];
	if (nargs == 2)
		type = ((uint32_t (*)(id, SEL, void *, uint64_t))f)(e, s, a,
		    0x1122334455667788);
	else
		type = ((uint32_t (*)(id, SEL, void *, uint64_t, uint32_t))f)(e,
		    s, a, 0x1122334455667788, 0x1234);
	printf("  %-64s type %#x: %x %x %x %x | %x\n", sel, type, a[0], a[1],
	    a[2], a[3], a[4]);
}

int
main(void)
{
	@autoreleasepool {
		void *m = dlopen("/System/Library/Frameworks/Metal.framework/Metal",
		    RTLD_NOW);
		id<MTLDevice> (*create)(void) = m == NULL ? NULL :
		    (id<MTLDevice> (*)(void))dlsym(m, "MTLCreateSystemDefaultDevice");
		id<MTLDevice> dev = create == NULL ? nil : create();
		if (dev == nil) {
			printf("no device\n");
			return (1);
		}
		id<MTLCommandQueue> q = [dev newCommandQueue];
		(void)[q commandBuffer];
		for (id e in @[[dev newSharedEvent], [dev newEvent]]) {
			printf("%s\n", NSStringFromClass([e class]).UTF8String);
			if ([e respondsToSelector: @selector(eventPort)])
				printf("  eventPort %#x\n", ((uint32_t (*)(id, SEL))
				    [e methodForSelector: @selector(eventPort)])(e,
				    @selector(eventPort)));
			show(e, "_encodeIOGPUKernelSignalEventCommandArgs:value:", 2);
			show(e, "_encodeIOGPUKernelSignalEventScheduledCommandArgs:value:", 2);
			show(e, "_encodeIOGPUKernelWaitEventCommandArgs:value:timeout:", 3);
		}
	}
	return (0);
}
