/*
 * pvgpuhost: the paravirtual GPU's host, on the Darling side: it attaches
 * to darwin.ko's AppleParavirtGPUHost (as root, outside the Apple jail),
 * takes what the Apple root's Metal driver sends (darwin_pvgpu.c: object
 * operations and submissions, in order) and replays it on Darling's Metal
 * (Indium).
 *
 * What it does so far:
 *   - function variants (driver method 0x104: {u32 function ref, u32
 *     resource, u64 offset, u64 length}): the code, a metallib (AIR), is
 *     read from the guest's buffer and loaded with newLibraryWithData:,
 *     and each of its functions made;
 *   - submissions are completed (status 0) without running them.
 *
 * Usage: pvgpuhost [SECONDS]   (default: until interrupted)
 * Build: sh build.sh pvgpuhost
 */
#define	IOKIT	1
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <mach/mach.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "iokit_user.c"

extern kern_return_t host_get_io_master(host_t, mach_port_t *);

/* darwin_pvgpu.c's host methods and message kinds */
#define	HOST_WAIT	0
#define	HOST_COMPLETE	1
#define	HOST_SELECT	2
#define	HOST_SELECT_RES	3
#define	MSG_SUBMIT	1
#define	MSG_METHOD	2
#define	HOST_HEADER	32

/* the driver's object methods */
#define	OBJ_FUNCTION	0x104

static mach_port_t host;
static id<MTLDevice> device;
static volatile sig_atomic_t stop;

/* functions by (guest, function ref) */
static NSMutableDictionary *functions;
static unsigned nlibs, nlibfail, nfuncs, nsubmits;

static void
on_signal(int sig)
{

	(void)sig;
	stop = 1;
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

static kern_return_t
host_call(uint32_t sel, uint64_t *in, uint32_t nin, uint64_t *out,
    uint32_t nout, void *sout, uint32_t *soutlen)
{
	static io_struct_inband_t so;
	mach_msg_type_number_t sc = soutlen != NULL ? *soutlen : 0, oc = nout;
	mach_vm_size_t oolsize = 0;
	uint64_t dummy[4];
	kern_return_t kr;

	kr = io_connect_method(host, sel, in, nin, NULL, 0, 0, 0, so, &sc,
	    out != NULL ? out : dummy, &oc, 0, &oolsize);
	if (soutlen != NULL) {
		memcpy(sout, so, sc < *soutlen ? sc : *soutlen);
		*soutlen = sc;
	}
	return (kr);
}

/*
 * A copy of len bytes at off in a guest's resource (HOST_SELECT_RES) or
 * device shmem (HOST_SELECT), or nil.
 */
static NSData *
guest_bytes(uint32_t sel, uint32_t gid, uint32_t id, uint64_t off,
    uint64_t len)
{
	uint64_t in[2] = { gid, id }, size = 0;
	mach_vm_address_t addr = 0;
	mach_vm_size_t msize = 0;
	NSData *d = nil;

	if (host_call(sel, in, 2, &size, 1, NULL, NULL) != KERN_SUCCESS ||
	    io_connect_map_memory_into_task(host, 0, mach_task_self(), &addr,
	    &msize, 1 /* kIOMapAnywhere */) != KERN_SUCCESS)
		return (nil);
	if (off <= msize && len <= msize - off)
		d = [NSData dataWithBytes:(void *)(addr + off) length:len];
	io_connect_unmap_memory_from_task(host, 0, mach_task_self(), addr);
	return (d);
}

/* 0x104: a function variant's metallib, loaded and its functions made */
static void
function_variant(uint32_t gid, const uint8_t *p, uint32_t len)
{
	uint32_t ref, res;
	uint64_t off, size;
	NSData *code;
	NSError *err = nil;
	id<MTLLibrary> lib;

	if (len < 24)
		return;
	ref = *(const uint32_t *)p;
	res = *(const uint32_t *)(p + 4);
	off = *(const uint64_t *)(p + 8);
	size = *(const uint64_t *)(p + 16);
	code = guest_bytes(HOST_SELECT_RES, gid, res, off, size);
	if (code == nil) {
		fprintf(stderr, "pvgpuhost: function %#x: no code (resource "
		    "%u, %#llx + %#llx)\n", ref, res, off, size);
		nlibfail++;
		return;
	}
	dispatch_data_t dd = dispatch_data_create(code.bytes, code.length,
	    NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
	lib = [device newLibraryWithData:dd error:&err];
	if (lib == nil) {
		fprintf(stderr, "pvgpuhost: function %#x: metallib of %llu "
		    "bytes not loaded: %s\n", ref, size,
		    err.localizedDescription.UTF8String);
		nlibfail++;
		return;
	}
	nlibs++;
	for (NSString *name in lib.functionNames) {
		id<MTLFunction> f = [lib newFunctionWithName:name];

		printf("pvgpuhost: function %#x: %s %s\n", ref,
		    f != nil ? "made" : "NOT made", name.UTF8String);
		if (f != nil) {
			functions[@[@(gid), @(ref)]] = f;
			nfuncs++;
		}
	}
}

int
main(int argc, char **argv)
{
	mach_port_t main_port;
	NDR_record_t ndr = NDR_record;
	io_object_t svc = MACH_PORT_NULL;
	static uint8_t rec[4096];
	uint64_t in[2];
	uint32_t len;
	kern_return_t kr, result = 0;
	time_t end;
	char m[256];

	@autoreleasepool {
	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	setvbuf(stdout, NULL, _IOLBF, 0);
	end = argc > 1 ? time(NULL) + atoi(argv[1]) : 0;
	device = MTLCreateSystemDefaultDevice();
	if (device == nil) {
		fprintf(stderr, "pvgpuhost: no Metal device\n");
		return (1);
	}
	functions = [NSMutableDictionary dictionary];
	host_get_io_master(mach_host_self(), &main_port);
	io_service_get_matching_service_bin(main_port, m,
	    match1(m, "IOProviderClass", "AppleParavirtGPUHost"), &svc);
	kr = io_service_open_extended(svc, mach_task_self(), 0, ndr, NULL, 0,
	    &result, &host);
	if (svc == MACH_PORT_NULL || kr != KERN_SUCCESS || result != 0) {
		fprintf(stderr, "pvgpuhost: no host connection (0x%x, 0x%x)\n",
		    kr, result);
		return (1);
	}
	printf("pvgpuhost: attached; Metal device %s\n",
	    device.name.UTF8String);
	while (!stop && (end == 0 || time(NULL) < end)) {
		@autoreleasepool {
		uint32_t kind, a, gid, plen;

		in[0] = 500;
		len = sizeof(rec);
		kr = host_call(HOST_WAIT, in, 1, NULL, 0, rec, &len);
		if (kr == (kern_return_t)0xe00002d6)	/* timeout */
			continue;
		if (kr != KERN_SUCCESS) {
			fprintf(stderr, "pvgpuhost: wait: 0x%x\n", kr);
			break;
		}
		gid = *(uint32_t *)(rec + 8);
		kind = *(uint32_t *)(rec + 16);
		a = *(uint32_t *)(rec + 20);
		plen = *(uint32_t *)(rec + 28);
		if (kind == MSG_METHOD && a == OBJ_FUNCTION)
			function_variant(gid, rec + HOST_HEADER, plen);
		else if (kind == MSG_SUBMIT) {
			nsubmits++;
			in[0] = *(uint64_t *)rec;
			in[1] = 0;
			(void)host_call(HOST_COMPLETE, in, 2, NULL, 0, NULL,
			    NULL);
		}
		}
	}
	printf("pvgpuhost: %u metallibs loaded (%u failed), %u functions, "
	    "%u submissions completed\n", nlibs, nlibfail, nfuncs, nsubmits);
	io_service_close(host);
	}
	return (0);
}
