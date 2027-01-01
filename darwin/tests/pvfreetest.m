/*
 * pvfreetest: a paravirtual GPU guest's memory let go while the host's GPU
 * may still use it, as darwin/pvgpu/darwin-display-host does when a guest deletes a
 * resource: a guest resource (AppleParavirtGPU method 9), mapped by the
 * host (AppleParavirtGPUHost method 3), a no-copy Metal buffer and a linear
 * texture on that mapping, GPU work drawing into it committed and NOT
 * waited for, the resource deleted by the guest (trap 1) and completed by
 * the host, the host's objects released and its mapping removed
 * (mach_vm_deallocate).  From then only the GPU driver's hold keeps the
 * pages; if anything writes them after they are freed, the kernel's
 * memory is damaged (this test exists because of such a panic).
 *
 * Modes (argv[2]): "wait" removes the mapping only when the buffer's
 * deallocator has run (darwin-display-host's way); "now" removes it at once.
 *
 * Build: sh pvfreetest.sh.  Run: sudo ./pvfreetest [rounds [wait|now]]
 */
#define	IOKIT	1
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "iokit_user.c"

extern kern_return_t host_get_io_master(host_t, mach_port_t *);

#define	W	2048		/* 2048x2048 BGRA: 16 MB */
#define	H	2048
#define	BPR	(W * 4)
#define	SIZE	((uint64_t)BPR * H)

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

static kern_return_t
connect_trap4(mach_port_t conn, uint32_t index, uint64_t p1, uint64_t p2,
    uint64_t p3, uint64_t p4)
{
	register uint64_t x0 __asm__("x0") = conn;
	register uint64_t x1 __asm__("x1") = index;
	register uint64_t x2 __asm__("x2") = p1;
	register uint64_t x3 __asm__("x3") = p2;
	register uint64_t x4 __asm__("x4") = p3;
	register uint64_t x5 __asm__("x5") = p4;
	register uint64_t x6 __asm__("x6") = 0;
	register uint64_t x7 __asm__("x7") = 0;
	register int64_t x16 __asm__("x16") = -100;

	__asm__ volatile("svc #0x80"
	    : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5),
	      "+r"(x6), "+r"(x7)
	    : "r"(x16)
	    : "memory", "cc");
	return ((kern_return_t)x0);
}

static kern_return_t
call(mach_port_t conn, uint32_t sel, uint64_t *in, uint32_t nin,
    void *sin, uint32_t sinlen, uint64_t *out, uint32_t *nout, void *sout,
    uint32_t *soutlen)
{
	io_struct_inband_t so;
	mach_msg_type_number_t sc = soutlen != NULL ? *soutlen : 0;
	mach_msg_type_number_t oc = nout != NULL ? *nout : 0;
	mach_vm_size_t oolsize = 0;
	uint64_t dummy[16];
	kern_return_t kr;

	kr = io_connect_method(conn, sel, in, nin, sin, sinlen, 0, 0, so, &sc,
	    out != NULL ? out : dummy, &oc, 0, &oolsize);
	if (sout != NULL && soutlen != NULL)
		memcpy(sout, so, sc < *soutlen ? sc : *soutlen);
	if (soutlen != NULL)
		*soutlen = sc;
	if (nout != NULL)
		*nout = oc;
	return (kr);
}

static mach_port_t
open_conn(mach_port_t main_port, const char *cls, uint32_t type)
{
	NDR_record_t ndr = NDR_record;
	mach_port_t conn = MACH_PORT_NULL;
	io_object_t svc = MACH_PORT_NULL;
	kern_return_t result = -1;
	char m[256];

	io_service_get_matching_service_bin(main_port, m,
	    match1(m, "IOProviderClass", cls), &svc);
	if (svc == MACH_PORT_NULL || io_service_open_extended(svc,
	    mach_task_self(), type, ndr, NULL, 0, &result, &conn) !=
	    KERN_SUCCESS || result != 0)
		return (MACH_PORT_NULL);
	return (conn);
}

/* the host's mapping: gone when the last holder lets go */
@interface Mapping : NSObject
@property (nonatomic) mach_vm_address_t addr;
@property (nonatomic) mach_vm_size_t size;
@end

static volatile unsigned unmapped, unmapped_running;
static volatile unsigned inflight;

@implementation Mapping
- (void)dealloc
{
	if (inflight != 0)
		__sync_fetch_and_add(&unmapped_running, 1);
	(void)mach_vm_deallocate(mach_task_self(), _addr, _size);
	__sync_fetch_and_add(&unmapped, 1);
}
@end

static mach_port_t guest, host;
static uint32_t gid;

/* the host's next message of kind/selector a, completed if it wants it */
static bool
host_take(uint32_t a, uint32_t *refp)
{
	static uint8_t rec[4096];
	uint64_t in[2];
	uint32_t len;
	int i;

	for (i = 0; i < 100; i++) {
		in[0] = 200;
		len = sizeof(rec);
		if (call(host, 0, in, 1, NULL, 0, NULL, NULL, rec, &len) !=
		    KERN_SUCCESS)
			return (false);
		gid = *(uint32_t *)(rec + 8);
		if (*(uint32_t *)(rec + 24) == 1) {	/* nq 1: answer it */
			in[0] = *(uint64_t *)rec;
			in[1] = 0;
			(void)call(host, 1, in, 2, NULL, 0, NULL, NULL, NULL,
			    NULL);
		}
		if (*(uint32_t *)(rec + 20) == a) {
			if (refp != NULL)
				*refp = *(uint32_t *)(rec + 32);
			return (true);
		}
	}
	return (false);
}

int
main(int argc, char **argv)
{
	int rounds = argc > 1 ? atoi(argv[1]) : 50, r, fails = 0;
	bool now = argc > 2 && strcmp(argv[2], "now") == 0;
	mach_port_t main_port;

	setvbuf(stdout, NULL, _IONBF, 0);
	if (getuid() != 0) {
		printf("pvfreetest: run as root\n");
		return (1);
	}
	@autoreleasepool {
	id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
	id<MTLCommandQueue> q = [dev newCommandQueue];

	host_get_io_master(mach_host_self(), &main_port);
	host = open_conn(main_port, "AppleParavirtGPUHost", 0);
	guest = open_conn(main_port, "AppleParavirtGPU", 5);
	if (dev == nil || host == MACH_PORT_NULL || guest == MACH_PORT_NULL) {
		printf("pvfreetest: no device, host or guest (is darwin-display-host "
		    "running?)\n");
		return (1);
	}
	for (r = 0; r < rounds; r++) {
		@autoreleasepool {
		uint8_t args[160], ro[88];
		uint64_t in[2], out[2];
		uint32_t soutlen = sizeof(ro), nout = 1, rid, made = 0;
		mach_vm_address_t addr = 0;
		mach_vm_size_t msize = 0;
		volatile uint32_t *gp;
		kern_return_t kr;
		Mapping *map;
		id<MTLBuffer> buf;
		id<MTLTexture> tex;
		id<MTLCommandBuffer> cb;
		MTLTextureDescriptor *td;
		int i;

		memset(args, 0, sizeof(args));
		*(uint64_t *)(args + 72) = SIZE;
		kr = call(guest, 9, NULL, 0, args, sizeof(args), NULL, NULL,
		    ro, &soutlen);
		gp = (volatile uint32_t *)*(uint64_t *)(ro + 8);
		rid = *(uint32_t *)(ro + 36);
		if (kr != KERN_SUCCESS || gp == NULL || !host_take(9, &made) ||
		    made != rid) {
			printf("FAIL: round %d: resource (%#x, id %u/%u)\n", r,
			    kr, rid, made);
			fails++;
			break;
		}
		gp[0] = 0x11111111;
		in[0] = gid;
		in[1] = rid;
		kr = call(host, 3, in, 2, NULL, 0, out, &nout, NULL, NULL);
		if (kr == KERN_SUCCESS)
			kr = io_connect_map_memory_into_task(host, 0,
			    mach_task_self(), &addr, &msize, 1);
		if (kr != KERN_SUCCESS || msize < SIZE ||
		    *(volatile uint32_t *)addr != 0x11111111) {
			printf("FAIL: round %d: host mapping (%#x)\n", r, kr);
			fails++;
			break;
		}
		map = [Mapping new];
		map.addr = addr;
		map.size = msize;
		buf = [dev newBufferWithBytesNoCopy:(void *)addr length:msize
		    options:MTLResourceStorageModeShared
		    deallocator:now ? nil : ^(void *p, NSUInteger l) {
			(void)map;
		}];
		td = [MTLTextureDescriptor
		    texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
		    width:W height:H mipmapped:NO];
		td.usage = MTLTextureUsageRenderTarget |
		    MTLTextureUsageShaderRead;
		td.storageMode = MTLStorageModeShared;
		tex = [buf newTextureWithDescriptor:td offset:0
		    bytesPerRow:BPR];
		if (buf == nil || tex == nil) {
			printf("FAIL: round %d: no-copy buffer or texture\n",
			    r);
			fails++;
			break;
		}
		/* GPU work into it: several clears, not waited for */
		cb = [q commandBuffer];
		for (i = 0; i < 8; i++) {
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
		}
		__sync_fetch_and_add(&inflight, 1);
		[cb addCompletedHandler:^(id<MTLCommandBuffer> c) {
			__sync_fetch_and_sub(&inflight, 1);
		}];
		[cb commit];
		/* the guest deletes it; the host answers: the kernel's
		 * reference and the guest's mapping are gone */
		kr = connect_trap4(guest, 1, rid, 0, 0, 0);
		if (kr != KERN_SUCCESS || !host_take(0x1001, &made) ||
		    made != rid) {
			printf("FAIL: round %d: deletion (%#x)\n", r, kr);
			fails++;
			break;
		}
		tex = nil;
		buf = nil;
		map = nil;		/* "now": unmapped here */
		cb = nil;
		}
		if (r % 10 == 9)
			printf("round %d: %u unmapped (%u with work in "
			    "flight), %u in flight\n", r + 1, unmapped,
			    unmapped_running, inflight);
	}
	for (r = 0; inflight != 0 && r < 1000; r++)
		usleep(10000);
	printf("pvfreetest: %s; %d rounds asked, %u mappings removed (%u "
	    "with GPU work in flight), %u still in flight\n",
	    fails == 0 ? "done" : "FAILED", rounds, unmapped,
	    unmapped_running, inflight);
	}
	return (fails != 0);
}
