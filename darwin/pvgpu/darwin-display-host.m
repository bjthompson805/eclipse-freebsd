/*
 * darwin-display-host: the paravirtual GPU's host, on the Darling side: it attaches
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
 *   - render pipelines (driver method 0x101, type 0xe): Metal's serialized
 *     descriptor decoded (see ser_node) and the pipeline made from the
 *     functions above;
 *   - submissions are completed (status 0) without running them.
 *
 * Usage: darwin-display-host [SECONDS]   (default: until interrupted)
 * Build: sh build.sh darwin-display-host
 */
#define	IOKIT	1
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <execinfo.h>
#include <libproc.h>
#include <signal.h>
#include <unistd.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "iokit_user.c"
#include "pvgpudisplay.h"

extern kern_return_t host_get_io_master(host_t, mach_port_t *);

/* darwin_pvgpu.c's host methods and message kinds */
#define	HOST_WAIT	0
#define	HOST_COMPLETE	1
#define	HOST_SELECT	2
#define	HOST_SELECT_RES	3
#define	MSG_SUBMIT	1
#define	MSG_METHOD	2
#define	HOST_HEADER	32

#define	HOST_SELECT_SURFACE 4
#define	HOST_INPUT	5	/* kind, three values: pvgpudisplay.h's */
#define	HOST_EVENT	6	/* submission, its command's offset */

/* IOGPU's resource create, and the driver's object methods */
#define	DEV_CREATE_RESOURCE 9
#define	OBJ_TEXTURE	0x100
#define	OBJ_STATE	0x101
#define	OBJ_TEXTURE_RELEASED 0x102
#define	OBJ_FUNCTION	0x104
#define	OBJ_VIEW	0x105	/* a texture view: of a texture, buffer or heap */
#define	HOST_RES_DELETED 0x1001	/* darwin.ko's: a resource deleted (trap 1) */
#define	HOST_GUEST_GONE	0x1002	/* darwin.ko's: a guest closed its device */
#define	HOST_SWAP	0x1003	/* darwin.ko's: a display swap (IOMFB) */
#define	HOST_DISPLAY	0x1004	/* darwin.ko's: a display plugged, unplugged */
#define	HOST_TITLE	0x1005	/* darwin.ko's: a display's window's title */
#define	HOST_CROP	0x1006	/* darwin.ko's: the part of a display shown */

static mach_port_t host;
static id<MTLDevice> device;
static volatile sig_atomic_t stop;

/* functions by (guest, function ref) */
static NSMutableDictionary *functions;
static unsigned nlibs, nlibfail, nfuncs, nsubmits;

/*
 * What was made once, for every guest that asks for the same again: a
 * library's functions by its code (function_variant), render pipelines by
 * what their descriptor sets (render_key), compute pipelines by their
 * function; NSNull for one that couldn't be made, not tried again.  Each
 * process makes the frameworks' shaders itself, and the host made them
 * all again, one at a time: 100-280 ms for each of RenderBox's render
 * pipelines, so the icon renderer's icon came after its own deadline
 * (9 s) and every application got the generic icon.
 */
static NSMutableDictionary *libcache, *rpcache, *cpcache;
static unsigned nlibcached, nrpcached, ncpcached;

/*
 * The time compiling takes (a session's start waits on it: WindowServer's
 * compute pipelines are answered only once made), by kind: libraries and
 * their functions (0x104), render pipelines (0x101), compute pipelines
 * (0x10a); a summary every 10 s while it grows (main), and a line for
 * any one that took over CT_SLOW ms.
 */
enum { CT_LIB, CT_RENDER, CT_COMPUTE, CT_KINDS };
static const char *ct_names[CT_KINDS] = { "libraries", "render pipelines",
    "compute pipelines" };
static uint64_t ct_ns[CT_KINDS];
static unsigned ct_n[CT_KINDS];
#define	CT_SLOW		100

static uint64_t
ct_now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec);
}

/* One compile of kind, started at t0 (ct_now), of what. */
static void
ct_add(int kind, uint64_t t0, const char *what)
{
	uint64_t ns = ct_now() - t0;

	ct_ns[kind] += ns;
	ct_n[kind]++;
	if (ns / 1000000 >= CT_SLOW)
		printf("darwin-display-host: %s took %llu ms\n", what,
		    (unsigned long long)(ns / 1000000));
}

/*
 * Where the time of each frame goes: with a file /var/run/pvgpu-times when
 * the host starts, a line in /var/tmp/pvgpu-times for each submission, once
 * the GPU is done with it, and for each display swap, once it is shown
 * (times in ms, the first the host's clock):
 *	S start guest seq ahead encode gpu draws passes upload-ms upload-KB
 *	    compile-ms pending
 *	W start display surface pointer-surface shown
 * ahead is look_ahead's, before start; gpu from the commit until done; swaps
 * shown is from start until handed to the compositor.
 */
static FILE *times;
static uint64_t tm_ahead, tm_upload, tm_upload_bytes;	/* the submission's */
static unsigned tm_passes;

static void
on_signal(int sig)
{

	(void)sig;
	stop = 1;
}

/*
 * The guest mappings removed last (PVResMap), and a fault's report: a
 * fault in one of them is a use of guest memory after its last holder
 * let go, which the report names.
 */
#define	NGONE	256
static struct {
	uint64_t	addr, size;
} gone_maps[NGONE];
static volatile unsigned gone_next;

static void
on_fault(int sig, siginfo_t *si, void *uc)
{
	void *frames[48];
	char line[160];
	uint64_t a = (uint64_t)(uintptr_t)si->si_addr;
	int i, n;

	(void)uc;
	n = snprintf(line, sizeof(line), "darwin-display-host: signal %d at address "
	    "%#llx\n", sig, (unsigned long long)a);
	write(2, line, n);
	for (i = 0; i < NGONE; i++)
		if (gone_maps[i].size != 0 && a >= gone_maps[i].addr &&
		    a - gone_maps[i].addr < gone_maps[i].size) {
			n = snprintf(line, sizeof(line), "darwin-display-host: in a "
			    "guest mapping let go (%#llx, %llu bytes; %u "
			    "removed since)\n",
			    (unsigned long long)gone_maps[i].addr,
			    (unsigned long long)gone_maps[i].size,
			    (gone_next - 1 - i) % NGONE);
			write(2, line, n);
		}
	n = backtrace(frames, 48);
	backtrace_symbols_fd(frames, n, 2);
	signal(sig, SIG_DFL);
	raise(sig);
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
	/* per call: completion handlers call this from Metal's thread too */
	io_struct_inband_t so;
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
	(void)mach_vm_deallocate(mach_task_self(), addr, msize);
	return (d);
}

/*
 * Metal's serialized pipeline descriptors (-[_MTLDevice
 * serializeRenderPipelineDescriptor:], what the driver sends in a render
 * pipeline operation) are trees.  A node is {u8 count, then count
 * fields {u8 key, u8 size, size bytes, little-endian}}; an array is {u32
 * count, u32 offset of each element}.  A field naming a node, an array or
 * a string holds its offset from the start of the node that has the
 * field.  The keys, from the deserializer (-[_MTLDevice
 * newRenderPipelineDescriptorWithSerializedData:...], its jump tables):
 *
 * pipeline: 0 label (string), 1 vertex function, 2 fragment function (the
 *   driver's function refs), 3 vertex descriptor (node), 4
 *   rasterSampleCount, 5 alphaToCoverageEnabled, 6 alphaToOneEnabled, 7
 *   rasterizationEnabled, 8 color attachments (array), 9 depth pixel
 *   format, 10 stencil pixel format, 11 inputPrimitiveTopology, 12-18
 *   tessellation, 21/22 vertex/fragment buffer mutability (arrays), 24
 *   vertexAmplificationMode, 25 supportIndirectCommandBuffers, 26
 *   maxVertexAmplificationCount, 27 sampleCoverage, 28 sampleMask, 30
 *   textureWriteRoundingMode, 45 alphaTestEnabled, 46 alphaTestFunction,
 *   47 logicOperationEnabled, 48 clipDistanceEnableMask, 49
 *   pointSmoothEnabled, 50 pointCoordLowerLeft, 51 pointSizeOutputVS, 52
 *   twoSideEnabled, 53/54 vertex/fragment depth compare clamp mask, 55
 *   logicOperation, 56 depthStencilWriteDisabled, 57
 *   needsCustomBorderColorSamplers, 58 explicitVisibilityGroupID.
 * color attachment: 0 index, 1 pixelFormat, 2 blendingEnabled, 3/4
 *   source/destination RGB blend factor, 5 rgbBlendOperation, 6/7
 *   source/destination alpha blend factor, 8 alphaBlendOperation, 9
 *   writeMask.
 * vertex descriptor: 0 attributes (array), 1 layouts (array).
 * attribute: 0 index, 1 format, 2 offset, 3 bufferIndex.
 * layout: 0 index, 1 stepFunction, 2 stepRate, 3 stride.
 * Absent fields have their defaults.
 */
#define	SER_KEYS	64

struct ser_node {
	uint64_t	have;			/* bit per key present */
	uint64_t	v[SER_KEYS];
	size_t		off;			/* where the node starts */
};

static bool
ser_node(const uint8_t *d, size_t len, size_t off, struct ser_node *n)
{
	size_t p;
	unsigned count, i;

	memset(n, 0, sizeof(*n));
	n->off = off;
	if (off + 1 > len)
		return (false);
	count = d[off];
	p = off + 1;
	for (i = 0; i < count; i++) {
		uint8_t key, size;
		uint64_t v = 0;

		if (p + 2 > len)
			return (false);
		key = d[p];
		size = d[p + 1];
		p += 2;
		if (size > 8 || p + size > len)
			return (false);
		for (unsigned b = 0; b < size; b++)
			v |= (uint64_t)d[p + b] << (8 * b);
		p += size;
		if (key < SER_KEYS) {
			n->have |= 1ULL << key;
			n->v[key] = v;
		}
	}
	return (true);
}

static bool
ser_has(const struct ser_node *n, unsigned key)
{

	return ((n->have & 1ULL << key) != 0);
}

/* The array a field points to: its count, and element i's offset. */
static unsigned
ser_array(const uint8_t *d, size_t len, const struct ser_node *n,
    unsigned key, size_t *at, unsigned max)
{
	size_t a;
	uint32_t count, i;

	if (!ser_has(n, key))
		return (0);
	a = n->off + n->v[key];
	if (a + 4 > len)
		return (0);
	count = *(const uint32_t *)(d + a);
	if (count > max || a + 4 + 4 * (size_t)count > len)
		return (0);
	for (i = 0; i < count; i++)
		at[i] = a + *(const uint32_t *)(d + a + 4 + 4 * i);
	return (count);
}

static NSString *
ser_string(const uint8_t *d, size_t len, const struct ser_node *n,
    unsigned key)
{
	size_t s;

	if (!ser_has(n, key) || (s = n->off + n->v[key]) >= len ||
	    memchr(d + s, 0, len - s) == NULL)
		return (nil);
	return ([NSString stringWithUTF8String:(const char *)d + s]);
}

/*
 * The key of guest GID's object REF (or resource) in the tables below: one
 * number.  An array of the two has the same hash as every other array of
 * two (CoreFoundation's is the count), so each lookup went through the
 * whole table: a third of the main thread's time with a page that has
 * thousands of textures.
 */
static NSNumber *
obj_key(uint32_t gid, uint32_t ref)
{

	return (@((long long)((uint64_t)gid << 32 | ref)));
}
#define	KEY_GID(k)	((uint32_t)((k).unsignedLongLongValue >> 32))
#define	KEY_REF(k)	((uint32_t)(k).unsignedLongLongValue)
/* a depth-stencil state's in sdescs, which has samplers by the same refs */
#define	DS_KEY(gid, ref)	obj_key((gid) | 1u << 30, (ref))

/* functions and pipelines by (guest, ref) */
static id
lookup(NSDictionary *dict, uint32_t gid, uint32_t ref)
{

	return (dict[obj_key(gid, ref)]);
}

static NSMutableDictionary *pipelines;
static bool trace;			/* PVGPU_TRACE (set in main) */
/*
 * PVGPU_SKIP=text: draws with a pipeline whose label or fragment function
 * has the text aren't made (to find which draw paints what).  Live:
 * SIGUSR1 reads the text again from the first line of $PVGPU_SKIP_FILE
 * (default /var/run/pvgpu-skip; empty or missing: nothing skipped).
 */
static char skip_draws[128];
static volatile sig_atomic_t skip_reread;
static NSMutableDictionary *pnames;	/* (guest, ref): "label fragment" */
static NSMutableDictionary *pblends;	/* (guest, ref): its attachments' blend */
static uint32_t rpref;			/* the pass's pipeline: its ref */
static uint32_t rdsref;			/* its depth-stencil state's */
static bool skipping(uint32_t, uint32_t);
/*
 * And to see what a pipeline's draws read: for draws with a pipeline whose
 * name has the first line of /var/run/pvgpu-watch (read on SIGUSR1 too),
 * fragment textures 0-7 and samplers 0-3 as bound, once per distinct set.
 */
static char watch_draws[128];
static NSString *rpname;		/* the pass's pipeline: its name */
static uint32_t rftex[16], rfsamp[4];	/* fragment textures', samplers' refs */
static NSMutableDictionary *sdescs;	/* (guest, ref): the sampler, said */
static NSMutableSet *watched;
static NSMutableDictionary *rwatch;	/* ref: texture 3s to read back */
static NSString *rpattach;		/* the pass's colour attachments */
/*
 * "snap:NAME" in the watch file: as NAME, and each render pass with a
 * draw of a watched pipeline has its colour attachment 0 copied when the
 * pass ends and written (when the submission is done) as
 * /var/tmp/pvgpu-watch/snap-NNNN.ppm and -a.pgm, in the order the passes
 * ran: what each of RenderBox's passes leaves, to find the one that
 * draws wrong.  At most SNAP_MAX a run.
 */
#define	SNAP_MAX	600
static id<MTLTexture> rcolor0;		/* the pass's colour attachment 0 */
static id<MTLTexture> rsnap;		/* to copy when the pass ends */
static NSMutableString *rsnapnames;	/* its watched pipelines */
static unsigned nsnaps;
/*
 * PVGPU_FIRST=N: only the first N draws of each render pass are made (to
 * see what the draws of a pass leave, one by one).  Live: a second line
 * "first N [REF | WxH [K]]" in /var/run/pvgpu-watch (read on SIGUSR1) sets
 * N, and with REF only for passes whose colour attachment 0 is the guest's
 * texture REF (the ref a watch snapshot names), with WxH only for those
 * whose colour attachment 0 is that size (the guest's refs vary from run
 * to run; sizes don't), and with K only the Kth of those since the file
 * was read.
 */
static unsigned first_env, first_draws, rpass_draws;
static uint32_t first_ref, rcolor0_ref, first_w, first_h;
static unsigned first_k, first_seen;
static unsigned skip_lo, skip_hi;	/* "skip A B": a limited pass's draws
					 * A..B (from 1) left out, binds kept */
static uint64_t now_ns(void);
static bool rebind_last;		/* "rebind" (same line): see
					 * draw_indexed */
static char rebind_slots[8] = "vfts";
static bool split_pass;			/* "split" (same line): the work
					 * before a limited pass is committed
					 * and waited for first */
static bool rlimited;			/* "first N" limits this pass */
static bool trace_pass;			/* and traces it (trace set for it) */
static uint32_t rfb0;			/* fragment buffer 0: its ref, */
static uint64_t rfb0_off;		/* its offset (a traced pass's draws) */
static uint32_t rvb0;			/* vertex buffer 0, the same */
static uint64_t rvb0_off;
/*
 * A limited, traced pass's last draw (indexed), replayed alone when the
 * pass ends into a scratch target cleared to white, with the same
 * objects: snapshotted as the next snap ("replay").  Its own pass, so
 * what differs from the real draw is only the pass around it.
 */
static id<MTLRenderPipelineState> rr_ps;
static id<MTLBuffer> rr_vb, rr_fb, rr_ib;
static uint64_t rr_voff, rr_foff, rr_ioff, rr_count;
static id<MTLTexture> rr_tex;
static id<MTLSamplerState> rr_smp;
static NSUInteger rr_type, rr_itype, rr_w, rr_h, rr_fmt;
static NSUInteger rr_dfmt, rr_sfmt;	/* the pass's depth, stencil formats */
static NSUInteger rdfmt, rsfmt;		/* (the pass's, as it begins) */
static MTLViewport rviewport;		/* the pass's state as last set */
static MTLScissorRect rscissor;
static bool rhave_viewport, rhave_scissor;
static uint32_t rsref[2];
static id<MTLDepthStencilState> rr_ds;
static MTLViewport rr_viewport;
static MTLScissorRect rr_scissor;
static bool rr_have_viewport, rr_have_scissor;
static uint32_t rr_sref[2];
static bool rr_skipped;			/* the first draw left out */
static MTLRenderPassDescriptor *rr_rp;	/* the limited pass's own (variant 4) */

/* whether "first N" limits the pass just begun (render_pass) */
static bool
first_limits(void)
{

	if (first_draws == 0)
		return (false);
	if (first_w == 0)
		return (first_ref == 0 || rcolor0_ref == first_ref);
	if (rcolor0.width != first_w || rcolor0.height != first_h)
		return (false);
	return (first_k == 0 || ++first_seen == first_k);
}
static NSMutableDictionary *pstrides;	/* PVGPU_TRACE: vertex buffer 1's */
static NSMutableDictionary *cpipelines;	/* (guest, ref): compute pipeline */
static unsigned npipes, npipefail;

/* A serialized render pipeline descriptor, as a descriptor. */
static MTLRenderPipelineDescriptor *
render_descriptor(uint32_t gid, const uint8_t *d, size_t len)
{
	MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
	struct ser_node root, n, e;
	size_t at[64];
	unsigned i, k, count;
	static uint64_t unknown;

	if (!ser_node(d, len, 0, &root))
		return (nil);
	rp.label = ser_string(d, len, &root, 0);
	if (ser_has(&root, 1))
		rp.vertexFunction = lookup(functions, gid, root.v[1]);
	if (ser_has(&root, 2))
		rp.fragmentFunction = lookup(functions, gid, root.v[2]);
	if (ser_has(&root, 3) &&
	    ser_node(d, len, root.off + root.v[3], &n)) {
		MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];

		count = ser_array(d, len, &n, 0, at, 31);
		for (i = 0; i < count; i++) {
			if (!ser_node(d, len, at[i], &e) || e.v[0] >= 31)
				continue;
			MTLVertexAttributeDescriptor *a = vd.attributes[e.v[0]];
			if (ser_has(&e, 1))
				a.format = e.v[1];
			if (ser_has(&e, 2))
				a.offset = e.v[2];
			if (ser_has(&e, 3))
				a.bufferIndex = e.v[3];
		}
		count = ser_array(d, len, &n, 1, at, 31);
		for (i = 0; i < count; i++) {
			if (!ser_node(d, len, at[i], &e) || e.v[0] >= 31)
				continue;
			MTLVertexBufferLayoutDescriptor *l = vd.layouts[e.v[0]];
			if (ser_has(&e, 1))
				l.stepFunction = e.v[1];
			if (ser_has(&e, 2))
				l.stepRate = e.v[2];
			if (ser_has(&e, 3))
				l.stride = e.v[3];
		}
		rp.vertexDescriptor = vd;
	}
	if (ser_has(&root, 4))
		rp.rasterSampleCount = root.v[4];
	if (ser_has(&root, 5))
		rp.alphaToCoverageEnabled = root.v[5] != 0;
	if (ser_has(&root, 6))
		rp.alphaToOneEnabled = root.v[6] != 0;
	if (ser_has(&root, 7))
		rp.rasterizationEnabled = root.v[7] != 0;
	count = ser_array(d, len, &root, 8, at, 8);
	for (i = 0; i < count; i++) {
		if (!ser_node(d, len, at[i], &e) || e.v[0] >= 8)
			continue;
		MTLRenderPipelineColorAttachmentDescriptor *c =
		    rp.colorAttachments[e.v[0]];
		if (ser_has(&e, 1))
			c.pixelFormat = e.v[1];
		if (ser_has(&e, 2))
			c.blendingEnabled = e.v[2] != 0;
		if (ser_has(&e, 3))
			c.sourceRGBBlendFactor = e.v[3];
		if (ser_has(&e, 4))
			c.destinationRGBBlendFactor = e.v[4];
		if (ser_has(&e, 5))
			c.rgbBlendOperation = e.v[5];
		if (ser_has(&e, 6))
			c.sourceAlphaBlendFactor = e.v[6];
		if (ser_has(&e, 7))
			c.destinationAlphaBlendFactor = e.v[7];
		if (ser_has(&e, 8))
			c.alphaBlendOperation = e.v[8];
		if (ser_has(&e, 9))
			c.writeMask = e.v[9];
		if (trace)
			printf("darwin-display-host:   attachment %llu: format %llu, keys "
			    "%#llx, blending %llu (rgb %llu %llu op %llu, alpha "
			    "%llu %llu op %llu), write mask %s%llu\n",
			    (unsigned long long)e.v[0],
			    (unsigned long long)e.v[1],
			    (unsigned long long)e.have,
			    (unsigned long long)e.v[2],
			    (unsigned long long)e.v[3],
			    (unsigned long long)e.v[4],
			    (unsigned long long)e.v[5],
			    (unsigned long long)e.v[6],
			    (unsigned long long)e.v[7],
			    (unsigned long long)e.v[8],
			    ser_has(&e, 9) ? "" : "(absent) ",
			    (unsigned long long)e.v[9]);
	}
	if (ser_has(&root, 9))
		rp.depthAttachmentPixelFormat = root.v[9];
	if (ser_has(&root, 10))
		rp.stencilAttachmentPixelFormat = root.v[10];
	if (ser_has(&root, 11))
		rp.inputPrimitiveTopology = root.v[11];
	if (ser_has(&root, 25))
		rp.supportIndirectCommandBuffers = root.v[25] != 0;
	/* the rest: noted once each, until they matter */
	for (k = 12; k < SER_KEYS; k++)
		if (ser_has(&root, k) && k != 25 && (unknown & 1ULL << k) == 0) {
			unknown |= 1ULL << k;
			printf("darwin-display-host: render pipeline key %u (= %llu) not "
			    "applied\n", k, (unsigned long long)root.v[k]);
		}
	return (rp);
}

static bool trace;			/* PVGPU_TRACE (set in main) */

/* PVGPU_TRACE: an object not decoded yet, as u32 words */
static void
hexdump(const char *what, uint32_t ref, const uint8_t *p, uint32_t len)
{
	uint32_t i;

	printf("darwin-display-host: %s %#x (%u bytes):", what, ref, len);
	for (i = 0; i + 4 <= len && i < 512; i += 4)
		printf("%s%x", i % 32 == 0 ? "\n  " : " ",
		    *(const uint32_t *)(p + i));
	printf("\n");
}

/*
 * 0x101, a state object: {u32 ref, then the serializer's operation {u32
 * type, u32 size, u32 ref, ...}}.  Type 0xe, a render pipeline: {..., u32
 * length, the serialized descriptor}.
 */
#define	OP_RENDER_PIPELINE	0xe
#define	OP_SAMPLER		3
#define	OP_DEPTH_STENCIL	4

static void sampler_object(uint32_t gid, const uint8_t *p, uint32_t len);
static void depth_stencil_object(uint32_t gid, const uint8_t *p,
    uint32_t len);

/*
 * rp's key in rpcache: what render_descriptor sets in a descriptor, its
 * functions by object (one per code, function_variant's cache), not the
 * label.  Two descriptors with the same key make the same pipeline.
 */
static NSData *
render_key(MTLRenderPipelineDescriptor *rp)
{
	NSMutableData *k = [NSMutableData data];
	uint64_t v;
	unsigned i;

#define	KEY(x)	(v = (uint64_t)(x), [k appendBytes:&v length:sizeof(v)])
	KEY((uintptr_t)(__bridge const void *)rp.vertexFunction);
	KEY((uintptr_t)(__bridge const void *)rp.fragmentFunction);
	KEY(rp.rasterSampleCount);
	KEY(rp.alphaToCoverageEnabled);
	KEY(rp.alphaToOneEnabled);
	KEY(rp.rasterizationEnabled);
	KEY(rp.depthAttachmentPixelFormat);
	KEY(rp.stencilAttachmentPixelFormat);
	KEY(rp.inputPrimitiveTopology);
	KEY(rp.supportIndirectCommandBuffers);
	for (i = 0; i < 8; i++) {
		MTLRenderPipelineColorAttachmentDescriptor *c =
		    rp.colorAttachments[i];

		if (c.pixelFormat == MTLPixelFormatInvalid)
			continue;
		KEY(i);
		KEY(c.pixelFormat);
		KEY(c.blendingEnabled);
		KEY(c.sourceRGBBlendFactor);
		KEY(c.destinationRGBBlendFactor);
		KEY(c.rgbBlendOperation);
		KEY(c.sourceAlphaBlendFactor);
		KEY(c.destinationAlphaBlendFactor);
		KEY(c.alphaBlendOperation);
		KEY(c.writeMask);
	}
	KEY(~0ULL);
	if (rp.vertexDescriptor != nil) {
		MTLVertexDescriptor *vd = rp.vertexDescriptor;

		for (i = 0; i < 31; i++) {
			MTLVertexAttributeDescriptor *a = vd.attributes[i];
			MTLVertexBufferLayoutDescriptor *l = vd.layouts[i];

			if (a.format != MTLVertexFormatInvalid) {
				KEY(i);
				KEY(a.format);
				KEY(a.offset);
				KEY(a.bufferIndex);
			}
			if (l.stride != 0) {
				KEY(0x100 + i);
				KEY(l.stride);
				KEY(l.stepFunction);
				KEY(l.stepRate);
			}
		}
	}
#undef KEY
	return (k);
}

static void
state_object(uint32_t gid, const uint8_t *p, uint32_t len)
{
	MTLRenderPipelineDescriptor *rp;
	id<MTLRenderPipelineState> ps;
	NSError *err = nil;
	uint32_t ref, type, dlen;

	if (len < 16)
		return;
	ref = *(const uint32_t *)p;
	type = *(const uint32_t *)(p + 4);
	if (type == OP_SAMPLER) {
		sampler_object(gid, p, len);
		return;
	}
	if (type == OP_DEPTH_STENCIL) {
		depth_stencil_object(gid, p, len);
		return;
	}
	if (type != OP_RENDER_PIPELINE || len < 20) {
		if (trace)
			hexdump("state object", ref, p, len);
		return;
	}
	dlen = *(const uint32_t *)(p + 16);
	if (dlen > len - 20)
		return;
	rp = render_descriptor(gid, p + 20, dlen);
	if (rp == nil) {
		fprintf(stderr, "darwin-display-host: pipeline %#x: descriptor not read\n",
		    ref);
		npipefail++;
		return;
	}
	if (rp.vertexFunction == nil) {
		fprintf(stderr, "darwin-display-host: pipeline %#x (%s): no vertex "
		    "function\n", ref, rp.label.UTF8String);
		npipefail++;
		return;
	}
	NSData *rkey = render_key(rp);
	id cached = rpcache[rkey];
	if (cached != nil) {
		ps = cached == [NSNull null] ? nil : cached;
		nrpcached++;
	} else {
		uint64_t t0 = ct_now();

		ps = [device newRenderPipelineStateWithDescriptor:rp
		    error:&err];
		ct_add(CT_RENDER, t0, rp.label != nil ?
		    rp.label.UTF8String : "a render pipeline");
		rpcache[rkey] = ps != nil ? (id)ps : (id)[NSNull null];
		printf("darwin-display-host: pipeline %#x %s: %s, %s + %s, color0 %lu, "
		    "%lu samples%s%s\n", ref, ps != nil ? "made" : "NOT made",
		    rp.label.UTF8String, rp.vertexFunction.name.UTF8String,
		    rp.fragmentFunction != nil ?
		    rp.fragmentFunction.name.UTF8String : "(none)",
		    (unsigned long)rp.colorAttachments[0].pixelFormat,
		    (unsigned long)rp.rasterSampleCount, ps == nil ? ": " : "",
		    ps == nil ? err.localizedDescription.UTF8String : "");
	}
	if (ps == nil) {
		npipefail++;
		return;
	}
	pipelines[obj_key(gid, ref)] = ps;
	/* (always: a single pass may be traced later) */
	if (pstrides == nil)
		pstrides = [NSMutableDictionary dictionary];
	pstrides[obj_key(gid, ref)] = @(rp.vertexDescriptor.layouts[1].stride);
	if (trace) {
		MTLVertexDescriptor *vd = rp.vertexDescriptor;

		printf("darwin-display-host:   pipeline %#x: depth format %lu, stencil "
		    "format %lu, color1 %lu, color0 write mask %lu\n", ref,
		    (unsigned long)rp.depthAttachmentPixelFormat,
		    (unsigned long)rp.stencilAttachmentPixelFormat,
		    (unsigned long)rp.colorAttachments[1].pixelFormat,
		    (unsigned long)rp.colorAttachments[0].writeMask);
		for (unsigned i = 0; i < 31; i++)
			if (vd.attributes[i].format != MTLVertexFormatInvalid)
				printf("darwin-display-host:   attribute %u: format %lu, "
				    "buffer %lu + %lu (stride %lu, step %lu)\n", i,
				    (unsigned long)vd.attributes[i].format,
				    (unsigned long)vd.attributes[i].bufferIndex,
				    (unsigned long)vd.attributes[i].offset,
				    (unsigned long)vd.layouts[
				    vd.attributes[i].bufferIndex].stride,
				    (unsigned long)vd.layouts[
				    vd.attributes[i].bufferIndex].stepFunction);
	}
	pnames[obj_key(gid, ref)] = [NSString stringWithFormat:@"%@ %@ "
	    "(colour formats %lu %lu)", rp.label != nil ? rp.label : @"",
	    rp.fragmentFunction != nil ? rp.fragmentFunction.name : @"(none)",
	    (unsigned long)rp.colorAttachments[0].pixelFormat,
	    (unsigned long)rp.colorAttachments[1].pixelFormat];
	{
		NSMutableString *bl = [NSMutableString string];

		for (unsigned i = 0; i < 2; i++) {
			MTLRenderPipelineColorAttachmentDescriptor *c =
			    rp.colorAttachments[i];

			[bl appendFormat:@" color%u blend %s rgb %lu %lu op %lu "
			    "alpha %lu %lu op %lu mask %#lx;", i,
			    c.blendingEnabled ? "on" : "off",
			    (unsigned long)c.sourceRGBBlendFactor,
			    (unsigned long)c.destinationRGBBlendFactor,
			    (unsigned long)c.rgbBlendOperation,
			    (unsigned long)c.sourceAlphaBlendFactor,
			    (unsigned long)c.destinationAlphaBlendFactor,
			    (unsigned long)c.alphaBlendOperation,
			    (unsigned long)c.writeMask];
		}
		[bl appendFormat:@" a2c %d, samples %lu, depth fmt %lu, stencil "
		    "fmt %lu, vertex %@",
		    rp.alphaToCoverageEnabled, (unsigned long)rp.rasterSampleCount,
		    (unsigned long)rp.depthAttachmentPixelFormat,
		    (unsigned long)rp.stencilAttachmentPixelFormat,
		    rp.vertexFunction.name];
		if (pblends == nil)
			pblends = [NSMutableDictionary dictionary];
		pblends[obj_key(gid, ref)] = bl;
	}
	if (skipping(gid, ref))
		printf("darwin-display-host: pipeline %#x: its draws are SKIPPED "
		    "(PVGPU_SKIP)\n", ref);
	npipes++;
}

static void
on_usr1(int sig)
{

	(void)sig;
	skip_reread = 1;
}

/* PVGPU_SKIP's text again, from the file, after a SIGUSR1 */
static void
skip_load(void)
{
	const char *path = getenv("PVGPU_SKIP_FILE");
	FILE *f;

	skip_reread = 0;
	skip_draws[0] = '\0';
	if ((f = fopen(path != NULL ? path : "/var/run/pvgpu-skip", "r")) != NULL) {
		if (fgets(skip_draws, sizeof(skip_draws), f) == NULL)
			skip_draws[0] = '\0';
		skip_draws[strcspn(skip_draws, "\r\n")] = '\0';
		fclose(f);
	}
	printf("darwin-display-host: draws skipped now: %s\n",
	    skip_draws[0] != '\0' ? skip_draws : "none");
	watch_draws[0] = '\0';
	first_draws = first_env;
	first_ref = first_w = first_h = 0;
	first_k = first_seen = 0;
	skip_lo = skip_hi = 0;
	split_pass = rebind_last = false;
	nsnaps = 0;	/* snapshots numbered (and counted) from here */
	if ((f = fopen("/var/run/pvgpu-watch", "r")) != NULL) {
		char line[64] = "";
		unsigned n, ref, w, h;
		int k;

		if (fgets(watch_draws, sizeof(watch_draws), f) == NULL)
			watch_draws[0] = '\0';
		watch_draws[strcspn(watch_draws, "\r\n")] = '\0';
		/* "first N [REF | WxH]" (see PVGPU_FIRST) */
		if (fgets(line, sizeof(line), f) != NULL &&
		    (k = sscanf(line, "first %u %ux%u %u", &n, &w, &h,
		    &first_k)) >= 3 && w != 0) {
			first_draws = n;
			first_w = w;
			first_h = h;
			if (k == 3)
				first_k = 0;
			printf("darwin-display-host: only the first %u draws of %s pass "
			    "into a %ux%u texture\n", n, first_k != 0 ? "one" :
			    "a", w, h);
		} else if (line[0] != '\0' &&
		    (k = sscanf(line, "first %u %x", &n, &ref)) >= 1) {
			first_draws = n;
			first_ref = k == 2 ? ref : 0;
			printf("darwin-display-host: only the first %u draws of %s\n", n,
			    first_ref != 0 ? "a pass into the watched texture" :
			    "each pass");
		}
		if (first_draws != 0 && fgets(line, sizeof(line), f) != NULL) {
			if (sscanf(line, "skip %u %u", &skip_lo,
			    &skip_hi) == 2)
				printf("darwin-display-host: draws %u-%u of a limited "
				    "pass left out\n", skip_lo, skip_hi);
			split_pass = strstr(line, "split") != NULL;
			rebind_last = strstr(line, "rebind") != NULL;
			/* "rebind=vfts": the slots unbound first (vertex,
			 * fragment buffer 0, texture 0, sampler 0) */
			strlcpy(rebind_slots, "vfts", sizeof(rebind_slots));
			if (strstr(line, "rebind=") != NULL)
				sscanf(strstr(line, "rebind=") + 7, "%7[a-z]",
				    rebind_slots);
			if (rebind_last)
				printf("darwin-display-host: a limited pass's last draw "
				    "gets the replay's state again (%s unbound "
				    "first)\n", rebind_slots);
			if (split_pass)
				printf("darwin-display-host: a limited pass starts a "
				    "command buffer of its own\n");
		}
		fclose(f);
	}
	printf("darwin-display-host: draws watched now: %s\n",
	    watch_draws[0] != '\0' ? watch_draws : "none");
	watched = nil;
	fflush(stdout);
}

/* whether this pipeline's draws are skipped (PVGPU_SKIP) */
static bool
skipping(uint32_t gid, uint32_t ref)
{
	NSString *name;

	if (skip_reread)
		skip_load();
	if (skip_draws[0] == '\0')
		return (false);
	name = pnames[obj_key(gid, ref)];
	return (name != nil && [name containsString:@(skip_draws)]);
}

/*
 * The driver's packed texture descriptor (-[PGSerializer
 * serializeTextureDescriptor:textureDescriptor:], 32 bytes): u32 {bits
 * 0-3 textureType, 4-6 flags, 8-15 usage, 16-31 pixelFormat}, u32 width,
 * height, depth, u16 mipmapLevelCount, sampleCount, arrayLength, resource
 * options (storage mode in bits 4-7), u64 (not known yet).
 */
static MTLTextureDescriptor *
texture_descriptor(const uint8_t *p)
{
	MTLTextureDescriptor *td = [MTLTextureDescriptor new];
	uint32_t w0 = *(const uint32_t *)p;

	td.textureType = w0 & 0xf;
	td.usage = (w0 >> 8) & 0xff;
	td.pixelFormat = w0 >> 16;
	td.width = *(const uint32_t *)(p + 4);
	td.height = *(const uint32_t *)(p + 8);
	td.depth = *(const uint32_t *)(p + 12);
	td.mipmapLevelCount = *(const uint16_t *)(p + 16);
	td.sampleCount = *(const uint16_t *)(p + 18);
	td.arrayLength = *(const uint16_t *)(p + 20);
	td.storageMode = (*(const uint16_t *)(p + 22) >> 4) & 0xf;
	return (td);
}

/*
 * The second texture descriptor (-[PGSerializer
 * serializeTextureDescriptor2:textureDescriptor:]), which the driver sends
 * when the host has supportsTextureDescriptor2 (darwin.ko says so): 39
 * bytes, packed: {u8 type (low 4 bits) and flags, u16 pixel format, u32
 * usage, u32 width, height, depth, u16 levels, samples, array length, u16
 * storage and options, u64, u32 swizzle}.  Its operations have their own
 * types: a texture 0x34 (0x34 bytes; the first descriptor's is 1, 0x2c),
 * one on an IOSurface 0x39 (0x38; 0xc or 0x2f, 0x30), one on a buffer
 * 0x37 (0x48; 9, 0x40), one in a heap 0x38 (0x44; 0x15, 0x3c).  The usage
 * bits past the first eight are Metal's private ones; the host's texture
 * gets the public ones.
 */
#define	TEXDESC2	39
#define	OP_TEXTURE	1
#define	OP_TEXTURE2	0x34
#define	OP_TEXTURE2_SIZE 0x34
#define	OP_HEAP_TEXTURE	0x15
#define	OP_HEAP_TEXTURE2 0x38

static MTLTextureDescriptor *
texture_descriptor2(const uint8_t *p)
{
	MTLTextureDescriptor *td = [MTLTextureDescriptor new];
	uint16_t v16;
	uint32_t v32;

	td.textureType = p[0] & 0xf;
	memcpy(&v16, p + 1, 2);
	td.pixelFormat = v16;
	memcpy(&v32, p + 3, 4);
	td.usage = v32 & 0xff;
	memcpy(&v32, p + 7, 4);
	td.width = v32;
	memcpy(&v32, p + 11, 4);
	td.height = v32;
	memcpy(&v32, p + 15, 4);
	td.depth = v32;
	memcpy(&v16, p + 19, 2);
	td.mipmapLevelCount = v16;
	memcpy(&v16, p + 21, 2);
	td.sampleCount = v16;
	memcpy(&v16, p + 23, 2);
	td.arrayLength = v16;
	memcpy(&v16, p + 25, 2);
	td.storageMode = (v16 >> 4) & 0xf;
	/* red, green, blue, alpha: 2, 3, 4, 5 is each channel its own */
	memcpy(&v32, p + 35, 4);
	if (v32 != 0x05040302 && v32 != 0) {
		static bool said;

		td.swizzle = MTLTextureSwizzleChannelsMake(p[35], p[36], p[37],
		    p[38]);
		if (!said)
			printf("darwin-display-host: a swizzled texture (%u %u %u %u)\n",
			    p[35], p[36], p[37], p[38]);
		said = true;
	}
	return (td);
}

/*
 * Our mapping of guest memory (a resource or an IOSurface, host methods 3
 * and 4, then IOConnectMapMemory), unmapped when the last of its users
 * lets it go: the resource table until the guest deletes the resource,
 * the textures and buffers on it, and the no-copy Metal buffers made on
 * it, which Indium keeps until the command buffers that use them have
 * completed (guest_buffer's deallocator).  So memory the guest let go
 * stays mapped only while the GPU may still use it.
 */
@interface PVResMap : NSObject
@property mach_vm_address_t addr;
@property (nonatomic) mach_vm_size_t size;
@end

/* guest memory mapped now (any thread lets a mapping go), and in all */
static volatile unsigned long maps_live, maps_made;
static volatile uint64_t maps_bytes;

@implementation PVResMap
- (void)setSize:(mach_vm_size_t)size
{
	/* set once, when the mapping is made */
	_size = size;
	__sync_fetch_and_add(&maps_live, 1);
	__sync_fetch_and_add(&maps_made, 1);
	__sync_fetch_and_add(&maps_bytes, size);
}

- (void)dealloc
{
	/*
	 * Not io_connect_unmap_memory_from_task: it removes a mapping of
	 * the connection's memory, which for the host is what it selected
	 * LAST (something else by now), so it refused, and every mapping
	 * stayed -- with the memory of resources the guest had deleted.
	 */
	if (self.addr != 0) {
		unsigned i = __sync_fetch_and_add(&gone_next, 1) % NGONE;

		gone_maps[i].addr = self.addr;
		gone_maps[i].size = _size;
		(void)mach_vm_deallocate(mach_task_self(), self.addr, _size);
	}
	__sync_fetch_and_sub(&maps_live, 1);
	__sync_fetch_and_sub(&maps_bytes, _size);
}
@end

/*
 * A guest texture.  One with guest memory (on an IOSurface, or a shared
 * or managed texture with its own resource) is laid out linearly there.
 * Indium can't make a buffer on our mapping of that memory
 * (newBufferWithBytesNoCopy isn't implemented), so the texture is the
 * host's own, copied from the guest's memory before a command buffer that
 * uses it and back after one that draws into it.  A private one has no
 * guest memory: only the GPU writes it.
 */
@class PVPool;

#define	TEX_LEVELS	16	/* more than any texture has */

@interface PVTexture : NSObject {
	volatile int _writes[TEX_LEVELS];
}
/*
 * Submissions not done that write a level (a bit of mask each) of a copied
 * texture.  Until the last one's download the host's copy of the level is
 * the newer: an upload would put the guest's old memory over it, and the
 * download then keep that (the Dock's icons, whose smaller levels the GPU
 * makes, stayed blank).  Each level for itself: a page that draws on a
 * canvas writes a picture into level 0 by the CPU and has the GPU make the
 * other levels of it.  Counted for the whole texture, the pictures written
 * meanwhile weren't read, and the old level 0 came back over them (the
 * trail behind the pointer on GitHub's page was loose blocks).
 */
- (void)writes:(int)d levels:(uint32_t)mask;
- (void)download:(uint32_t)mask;
@property (strong) id<MTLTexture> texture;
@property (strong) PVPool *pool;	/* memoryless: no texture of its own */
@property (strong) id<MTLBuffer> memory; /* the no-copy buffer it's on */
@property (strong) PVResMap *map;	/* the guest memory it's on, or nil */
@property uint32_t rid;			/* the resource that made it, or 0 */
@property uint32_t surface;		/* IOSurface ID, or 0 */
@property uint32_t surfWidth, surfHeight, surfFormat; /* the surface's own */
@property uint8_t *bytes;		/* the guest's memory, or NULL */
@property uint64_t bytesPerRow;
@property BOOL copied;			/* a copy of it (see texture_made) */
@property uint64_t memSize;		/* its guest memory's bytes, from bytes */
@property (strong) PVTexture *parent;	/* a view's texture: its copy is that */
@property uint32_t firstLevel;		/* a view's level 0 in parent */
@property uint32_t big;			/* host-owned and large: its guest + 1 */
@end

/*
 * A memoryless texture has no memory on a Mac: it is a render pass's
 * attachment that is neither loaded nor stored, and lives in the GPU's
 * tile memory.  So a guest keeps as many as it likes: WindowServer makes
 * one the size of the display (RGBA16Float, 40 MB if it had memory) for
 * nearly every frame and lets them go some 80 at a time.  Here an
 * attachment needs a texture, but nothing in it outlives its pass, so all
 * the memoryless textures of one description share the host's: a pool of
 * as many as one pass names at once (pass_texture), nearly always one.
 * A pool lasts as long as a guest texture of its description does; its
 * users are counted on any thread (a texture goes when the GPU work that
 * uses it is done), and it is found and let go on the main one only.
 */
@interface PVPool : NSObject {
	volatile int _users;
}
@property (strong) MTLTextureDescriptor *desc;	/* the host's: private */
@property (strong) NSMutableArray *backing;	/* id<MTLTexture>, made in use */
- (void)users:(int)d;
- (int)users;
@end

@implementation PVPool
- (void)users:(int)d
{
	__sync_fetch_and_add(&_users, d);
}

- (int)users
{
	return (_users);
}
@end

static NSMutableDictionary *pools;	/* description: PVPool */
static unsigned nmemoryless, npooled, npooled_most;

/* the pool for memoryless textures as td describes, made if there is none */
static PVPool *
memoryless_pool(MTLTextureDescriptor *td)
{
	NSString *k = [NSString stringWithFormat:@"%lu %lux%lux%lu %lu %lu %lu "
	    "%lu %#lx", (unsigned long)td.textureType, (unsigned long)td.width,
	    (unsigned long)td.height, (unsigned long)td.depth,
	    (unsigned long)td.pixelFormat, (unsigned long)td.sampleCount,
	    (unsigned long)td.mipmapLevelCount, (unsigned long)td.arrayLength,
	    (unsigned long)td.usage];
	PVPool *p;

	/* those no guest texture uses any more go, with their textures */
	for (NSString *o in pools.allKeys) {
		p = pools[o];
		if (p.users == 0 && ![o isEqual:k]) {
			npooled -= (unsigned)p.backing.count;
			[pools removeObjectForKey:o];
		}
	}
	if ((p = pools[k]) == nil) {
		p = [PVPool new];
		td.storageMode = MTLStorageModePrivate;
		p.desc = td;
		p.backing = [NSMutableArray array];
		pools[k] = p;
	}
	return (p);
}

/*
 * Host-owned textures of a million pixels or more held now (let go on any
 * thread), and the most.  Guests make them the size of the display for
 * nearly every frame, and a texture the guest has let go lives until
 * the GPU work that uses it is done: with the GPU behind, 70 of 40 MB each
 * were held within ten seconds and the machine ran out of memory.  So
 * past big_limit (PVGPU_BIG_LIMIT) the host waits for that work
 * (replay_submission) before it takes the guest's next message.
 */
static unsigned big_limit = 24;
static volatile unsigned big_live;
static unsigned big_most, big_waits;
static bool big_log;			/* PVGPU_BIG: each one said (set in main) */
/* those the guest let go, and of them those gone (not held by GPU work) */
static volatile unsigned big_dropped, big_gone;

/* upload/download: only for a copied texture; the others are the memory */
@implementation PVTexture
- (void)dealloc
{
	[self.pool users:-1];
	if (self.big != 0) {
		__sync_fetch_and_sub(&big_live, 1);
		__sync_fetch_and_add(&big_gone, 1);
		if (big_log)
			printf("darwin-display-host: big: %.1f s: guest %u's %lux%lu let go; "
			    "%u held, %u of them let go by the guest\n",
			    clock_gettime_nsec_np(CLOCK_MONOTONIC) /
			    1e9, self.big - 1, (unsigned long)self.texture.width,
			    (unsigned long)self.texture.height, big_live,
			    big_dropped - big_gone);
	}
}

/*
 * The levels of a copied texture's guest memory, and where each starts
 * (offs[l], rows bpr[l] apart): the guest's driver packs a 2D texture's
 * levels one after the other, each row as long as its pixels (a 256x256
 * RGBA16Float of 6 levels: 698880 bytes, in 704512, 43 pages of 16 KB; a
 * 640x360 RGBA8 of 4: 1224000 in 1228800).  Only level 0 when the memory
 * doesn't bear that out (more than a page left over, or too small).
 * Before, only level 0 was copied: the Dock's icons are mipmapped and
 * sampled smaller, so they read levels the host never had.
 */
- (unsigned)levels:(uint64_t *)offs rows:(uint64_t *)bpr max:(unsigned)max
{
	id<MTLTexture> x = self.texture;
	const uint64_t w = x.width, bpp = w != 0 ? self.bytesPerRow / w : 0;
	uint64_t off = 0;
	unsigned n = (unsigned)MIN(x.mipmapLevelCount, max), l;

	offs[0] = 0;
	bpr[0] = self.bytesPerRow;
	if (n <= 1 || x.textureType != MTLTextureType2D ||
	    bpp * w != self.bytesPerRow || (bpp & (bpp - 1)) != 0 ||
	    bpp == 0 || bpp > 16)
		return (1);
	for (l = 0; l < n; l++) {
		offs[l] = off;
		bpr[l] = bpp * MAX(w >> l, 1);
		off += bpr[l] * MAX(x.height >> l, 1);
	}
	if (off > self.memSize || self.memSize - off >= 16384)
		return (1);
	return (n);
}

- (void)writes:(int)d levels:(uint32_t)mask
{
	for (unsigned l = 0; l < TEX_LEVELS; l++)
		if ((mask & 1u << l) != 0)
			__sync_fetch_and_add(&_writes[l], d);
}

- (void)upload
{
	if (self.parent != nil) {
		[self.parent upload];
		return;
	}
	if (self.copied) {
		uint64_t offs[TEX_LEVELS], bpr[TEX_LEVELS];
		const unsigned n = [self levels:offs rows:bpr max:TEX_LEVELS];
		const uint64_t t0 = times != NULL ? ct_now() : 0;

		for (unsigned l = 0; l < n; l++) {
			const uint64_t h = MAX(self.texture.height >> l, 1);

			if (__sync_fetch_and_add(&_writes[l], 0) != 0)
				continue;
			[self.texture replaceRegion:MTLRegionMake2D(0, 0,
			    MAX(self.texture.width >> l, 1), h) mipmapLevel:l
			    withBytes:self.bytes + offs[l] bytesPerRow:bpr[l]];
			tm_upload_bytes += bpr[l] * h;
		}
		if (times != NULL)
			tm_upload += ct_now() - t0;
		/* PVGPU_TRACE: whether the guest's memory holds anything */
		if (trace && self.texture.width >= 256) {
			uint64_t n = 0, i, total = self.bytesPerRow *
			    self.texture.height;

			for (i = 0; i + 8 <= total; i += total / 4096 & ~7ULL)
				n += *(const uint64_t *)(self.bytes + i) != 0;
			printf("darwin-display-host:   uploaded %lux%lu (format %lu) "
			    "from the guest: %llu of 4096 samples not 0\n",
			    (unsigned long)self.texture.width,
			    (unsigned long)self.texture.height,
			    (unsigned long)self.texture.pixelFormat,
			    (unsigned long long)n);
		}
	}
}

- (void)download:(uint32_t)mask
{
	if (self.copied) {
		uint64_t offs[TEX_LEVELS], bpr[TEX_LEVELS];
		const unsigned n = [self levels:offs rows:bpr max:TEX_LEVELS];

		for (unsigned l = 0; l < n; l++)
			if ((mask & 1u << l) != 0)
				[self.texture getBytes:self.bytes + offs[l]
			    bytesPerRow:bpr[l] fromRegion:MTLRegionMake2D(0, 0,
			    MAX(self.texture.width >> l, 1),
			    MAX(self.texture.height >> l, 1)) mipmapLevel:l];
	}
}
@end

static NSMutableDictionary *textures;	/* (guest, ref): PVTexture */

/* the texture at key k is the guest's no longer */
static void
texture_dropped(NSNumber *k)
{
	PVTexture *t = textures[k];

	if (t != nil && t.big != 0)
		__sync_fetch_and_add(&big_dropped, 1);
	[textures removeObjectForKey:k];
}
static unsigned ntextures, ntexfail, ntexreleased;

/*
 * Our mappings of guest resources, by (guest, resource ID): kept until the
 * guest deletes the resource (resource_deleted).
 */
static NSMutableDictionary *resmaps;	/* (guest, resource ID): PVResMap */

static PVResMap *
res_mapping(uint32_t gid, uint32_t rid)
{
	NSNumber *k = obj_key(gid, rid);
	uint64_t in[2] = { gid, rid }, size = 0;
	mach_vm_address_t addr = 0;
	mach_vm_size_t msize = 0;
	PVResMap *m;

	if ((m = resmaps[k]) != nil)
		return (m);
	if (host_call(HOST_SELECT_RES, in, 2, &size, 1, NULL, NULL) !=
	    KERN_SUCCESS || io_connect_map_memory_into_task(host, 0,
	    mach_task_self(), &addr, &msize, 1) != KERN_SUCCESS)
		return (nil);
	m = [PVResMap new];
	m.addr = addr;
	m.size = msize;
	resmaps[k] = m;
	return (m);
}

/* A guest resource's bytes (mapped, kept as above) and size in *sizep. */
static uint8_t *
res_map(uint32_t gid, uint32_t rid, uint64_t *sizep)
{
	PVResMap *m = res_mapping(gid, rid);

	if (m == nil)
		return (NULL);
	*sizep = m.size;
	return ((uint8_t *)(uintptr_t)m.addr);
}

/*
 * A guest buffer: its resource (kept mapped) and the host's copy,
 * refreshed from the guest's before each command buffer that uses it.
 */
@interface PVBuffer : NSObject
@property (strong) id<MTLBuffer> buffer;
@property (strong) PVResMap *map;	/* the guest memory (bytes) */
@property uint32_t rid;			/* its resource */
@property uint8_t *bytes;
@property uint64_t length;
@property BOOL copied;			/* not on the guest's memory */
@end

@implementation PVBuffer
@end

static NSMutableDictionary *buffers;	/* (guest, ref): PVBuffer */
static NSMutableDictionary *samplers;	/* (guest, ref): MTLSamplerState */
static NSMutableDictionary *dsstates;	/* (guest, ref): MTLDepthStencilState */
static unsigned nbuffers, nsamplers, ndsstates;

/*
 * The guest's memory (size bytes at bytes, mapped 16K-aligned, darwin.ko's
 * 16K blocks) as a buffer the GPU uses in place, or nil: Indium's
 * newBufferNoCopy, agxdrm's GEM_USERPTR.
 */
static bool force_copy;		/* PVGPU_COPY: the copying path, to compare */
static bool own_memoryless;	/* PVGPU_OWN_MEMORYLESS: none shared, to compare */

static id<MTLBuffer>
guest_buffer(uint8_t *bytes, uint64_t size, PVResMap *map)
{

	if (force_copy)
		return (nil);
	/* the deallocator holds the mapping for as long as the buffer lives */
	return ([device newBufferWithBytesNoCopy:bytes
	    length:(size + 16383) & ~(uint64_t)16383
	    options:MTLResourceStorageModeShared
	    deallocator:^(void *p, NSUInteger l) { (void)map; }]);
}

/*
 * IOSurfaces' memory, mapped and imported, by surface ID (darwin.ko never
 * gives an ID twice).  A video or a page's tiles go round a few surfaces,
 * with a new texture for each picture: mapping 15 MB for the GPU each time
 * was almost half of the main thread's work while GitHub's page scrolled.
 * Kept until SURFACE_KEEP after the last texture was made on it, so a
 * surface the guest has let go is not kept alive for long.
 */
@interface PVSurfaceMemory : NSObject
@property (strong) PVResMap *map;
@property (strong) id<MTLBuffer> buffer;	/* or nil: not importable */
@property uint64_t used;		/* now_ns() */
@end

@implementation PVSurfaceMemory
@end

#define	SURFACE_KEEP	2000000000ULL	/* ns */
static NSMutableDictionary *surfmems;	/* surface ID: PVSurfaceMemory */
static unsigned nsurfmade, nsurfreused;

/* The surfaces not used for a while go; often called, looks twice a second. */
static void
surface_memory_sweep(void)
{
	static uint64_t last;
	const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
	NSMutableArray *old;

	if (surfmems.count == 0 || now - last < 500000000)
		return;
	last = now;
	old = [NSMutableArray array];
	for (NSNumber *k in surfmems)
		if (now - ((PVSurfaceMemory *)surfmems[k]).used > SURFACE_KEEP)
			[old addObject:k];
	[surfmems removeObjectsForKeys:old];
}

static unsigned ntexcopied, nbufcopied;

/*
 * A guest texture.  One with guest memory (bytes, size bytes, rows bpr
 * apart) is a linear texture on that memory: what the GPU draws is in the
 * guest's surface, what the guest's CPU writes is what the GPU samples.
 * Only when Indium can't make that (more than one level, say) is it the
 * host's own texture, copied in before and out after each command buffer
 * that uses it, and said so.  One without guest memory is the host's own,
 * private, if the guest's is private; a memoryless one has no texture but
 * its pool's (PVPool).  False if it could not be made.
 */
static bool
texture_made(uint32_t gid, uint32_t ref, MTLTextureDescriptor *td,
    uint8_t *bytes, uint64_t size, uint64_t offset, uint64_t bpr,
    uint32_t surface, PVResMap *map)
{
	PVTexture *t = [PVTexture new];
	id<MTLTexture> tex = nil;
	id<MTLBuffer> mem = nil;

	/*
	 * Memory that can't hold the texture isn't its memory: a copy made
	 * from it read past the mapping (and faulted, once the mappings
	 * around it were really removed).  Said, and the texture left
	 * without guest memory.
	 */
	if (bytes != NULL && (offset > size ||
	    bpr * td.height * td.depth > size - offset)) {
		printf("darwin-display-host: texture %#x (%lux%lu, %llu bytes per row): "
		    "its memory is %llu bytes at %llu: NOT USED\n", ref,
		    (unsigned long)td.width, (unsigned long)td.height,
		    (unsigned long long)bpr, (unsigned long long)size,
		    (unsigned long long)offset);
		bytes = NULL;
		map = nil;
	}
	if (bytes == NULL && td.storageMode == MTLStorageModeMemoryless &&
	    !own_memoryless) {
		t.pool = memoryless_pool(td);
		[t.pool users:1];
		texture_dropped(obj_key(gid, ref));
		textures[obj_key(gid, ref)] = t;
		ntextures++;
		nmemoryless++;
		return (true);
	}
	if (bytes != NULL) {
		td.storageMode = MTLStorageModeShared;
		/*
		 * AGX's linear rows are a multiple of 16 bytes apart; the
		 * guest's driver packs a one-row texture's (4 for 1x1 BGRA),
		 * whose stride nothing reads: rounding it up is exact.
		 */
		if (td.height == 1 && td.depth == 1 && bpr % 16 != 0)
			bpr = (bpr + 15) & ~(uint64_t)15;
		if (surface != 0) {
			PVSurfaceMemory *sm = surfmems[@(surface)];

			if (sm == nil || sm.map != map) {
				sm = [PVSurfaceMemory new];
				sm.map = map;
				sm.buffer = guest_buffer(bytes, size, map);
				if (surfmems == nil)
					surfmems = [NSMutableDictionary dictionary];
				surfmems[@(surface)] = sm;
				nsurfmade++;
			} else
				nsurfreused++;
			sm.used = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
			mem = sm.buffer;
		} else
			mem = guest_buffer(bytes, size, map);
		if (mem != nil)
			tex =[mem newTextureWithDescriptor:td offset:offset
			    bytesPerRow:bpr];
		if (tex == nil) {
			printf("darwin-display-host: texture %#x (%lux%lu, format %lu, "
			    "%lu levels; %llu bytes per row, %llu of memory): "
			    "not on the guest's memory: COPIED\n",
			    ref, (unsigned long)td.width,
			    (unsigned long)td.height,
			    (unsigned long)td.pixelFormat,
			    (unsigned long)td.mipmapLevelCount,
			    (unsigned long long)bpr,
			    (unsigned long long)(size - offset));
			t.copied = YES;
			ntexcopied++;
		}
	} else
		td.storageMode = MTLStorageModePrivate;
	if (tex == nil)
		tex = [device newTextureWithDescriptor:td];
	if (tex == nil) {
		ntexfail++;
		return (false);
	}
	t.texture = tex;
	t.memory = mem;
	t.map = map;
	t.surface = surface;
	t.bytes = bytes != NULL ? bytes + offset : NULL;	/* the plane's */
	t.memSize = bytes != NULL ? size - offset : 0;
	t.bytesPerRow = bpr;
	if (mem == nil && td.width * td.height >= 1000000) {
		unsigned live = __sync_add_and_fetch(&big_live, 1);

		t.big = gid + 1;
		if (live > big_most)
			big_most = live;
		if (big_log)
			printf("darwin-display-host: big: %.1f s: guest %u texture %#x "
			    "%lux%lu format %lu usage %#lx samples %lu levels "
			    "%lu%s; %u held\n",
			    clock_gettime_nsec_np(CLOCK_MONOTONIC) / 1e9, gid,
			    ref, (unsigned long)td.width,
			    (unsigned long)td.height,
			    (unsigned long)td.pixelFormat,
			    (unsigned long)td.usage,
			    (unsigned long)td.sampleCount,
			    (unsigned long)td.mipmapLevelCount,
			    t.copied ? " (copied)" : "", big_live);
	}
	texture_dropped(obj_key(gid, ref));
	textures[obj_key(gid, ref)] = t;
	ntextures++;
	return (true);
}

/*
 * Method 9, a resource made: {u32 its ID, u32 type, u64 GPU address},
 * then IOGPU's arguments (0x70 bytes) and, for textures, the driver's
 * operation.  The driver's own fields in IOGPU's arguments, at 0x58: {u32
 * kind, u32 object ref, u64 length (a buffer) or its operation's size}.
 *   kind 1, a buffer of that length; its memory is the resource's.
 *   kind 2, a texture with its own memory; kind 4, the same on the
 *     resource made before it: the operation is 0x40 bytes (bytes per row
 *     at 0x28), then {u32 0x2c, u32 ref, the texture descriptor}.
 *   kind 3, a texture with depth and stencil (a WebGL canvas's), as kind 2
 *     with more before the texture operation.
 *   kind 6, a texture on an IOSurface (resource type 0x82; the surface's
 *     ID at 0x38 of IOGPU's arguments): {u32 0xc, u32 0x30, u32 ref, the
 *     texture descriptor, u16 plane, u16 rotation}.
 */
static bool trace;			/* PVGPU_TRACE (set in main) */

#define	RES_IOSURFACE		0x82
#define	RES_ARGS		0x70
#define	RES_ARG_SURFACE		0x38
#define	RES_ARG_DRIVER		0x58
#define	RES_BUFFER		1
#define	RES_TEXTURE		2
#define	RES_TEXTURE_PLANES	3
#define	RES_TEXTURE_PREV	4
#define	RES_SURFACE_TEXTURE	6
#define	OP_IOSURFACE_TEXTURE	0xc
#define	OP_IOSURFACE_TEXTURE2	0x39	/* with the second descriptor */
#define	TEX_OP_PREFIX		0x40
#define	TEX_OP_OFFSET		0x4	/* u32: where in its memory it starts */
#define	TEX_OP_BPR		0x28

static uint32_t last_rid, last_gid;

/* what each resource made, by (guest, resource ID): its (guest, ref) */
static NSMutableDictionary *resobjs;
static unsigned nresdeleted;

/* texture (gid, ref), just made, is resource rid's: it goes with it */
static void
texture_of_resource(uint32_t gid, uint32_t ref, uint32_t rid)
{
	PVTexture *t = textures[obj_key(gid, ref)];

	t.rid = rid;
	resobjs[obj_key(gid, rid)] = obj_key(gid, ref);
}

static void
resource_made(uint32_t gid, const uint8_t *p, uint32_t len)
{
	const uint8_t *in = p + 16, *op = in + RES_ARGS;
	uint64_t sin[2], sout[6], size, length;
	uint32_t n = 6, ref, sid, plane, kind, rid, prev;
	mach_vm_address_t addr = 0;
	mach_vm_size_t msize = 0;
	MTLTextureDescriptor *td;
	PVResMap *map;
	PVBuffer *b;
	uint8_t *mem;

	if (len < 16 + RES_ARGS)
		return;
	rid = *(const uint32_t *)p;
	/* "the resource made before it" is the guest's own */
	prev = last_gid == gid ? last_rid : 0;
	last_rid = rid;
	last_gid = gid;
	kind = *(const uint32_t *)(in + RES_ARG_DRIVER);
	ref = *(const uint32_t *)(in + RES_ARG_DRIVER + 4);
	length = *(const uint64_t *)(in + RES_ARG_DRIVER + 8);
	if (trace)
		printf("darwin-display-host: resource %u: type %#x, size %llu, kind %u, "
		    "ref %#x, length %llu (the one before: %u)\n", rid,
		    *(const uint32_t *)(p + 4),
		    (unsigned long long)*(const uint64_t *)(in + 72), kind,
		    ref, (unsigned long long)length, prev);
	/* a type neither plain nor an IOSurface's: IOGPU's arguments */
	if (trace && *(const uint32_t *)(p + 4) != 0 &&
	    *(const uint32_t *)(p + 4) != RES_IOSURFACE)
		hexdump("resource arguments", rid, p, MIN(len, 16 + RES_ARGS +
		    0x80));
	switch (kind) {
	case RES_BUFFER:
		if ((map = res_mapping(gid, rid)) == nil ||
		    (size = map.size) < length) {
			fprintf(stderr, "darwin-display-host: buffer %#x: resource %u "
			    "not mapped\n", ref, rid);
			return;
		}
		mem = (uint8_t *)(uintptr_t)map.addr;
		b = [PVBuffer new];
		b.bytes = mem;
		b.length = length;
		b.map = map;
		b.rid = rid;
		/* the guest's memory itself; a copy only if Indium refuses it */
		if ((b.buffer = guest_buffer(mem, size, map)) == nil) {
			printf("darwin-display-host: buffer %#x (%llu bytes): not on the "
			    "guest's memory: COPIED\n", ref,
			    (unsigned long long)length);
			b.buffer = [device newBufferWithLength:length
			    options:MTLResourceStorageModeShared];
			b.copied = YES;
			nbufcopied++;
		}
		if (b.buffer == nil)
			return;
		buffers[obj_key(gid, ref)] = b;
		resobjs[obj_key(gid, rid)] = obj_key(gid, ref);
		nbuffers++;
		return;
	case RES_TEXTURE:
	case RES_TEXTURE_PLANES:
	case RES_TEXTURE_PREV:
		if (len < 16 + RES_ARGS + TEX_OP_PREFIX + 8 + 32)
			return;
		/*
		 * The prefix is 0x40 bytes for a texture of one level and
		 * longer for more (a 128x128 one with all its levels: 0x90
		 * more), so the texture operation is found by what it is:
		 * {u32 size (0x2c: the first descriptor, 0x34: the
		 * second), u32 the ref, the descriptor}.  Read at 0x40
		 * regardless, such a texture came out as garbage, was not
		 * made, and every pass drawing into it was dropped
		 * (CoreAnimation's surface textures: the screen stayed
		 * black).
		 *
		 * The second's type, before its size, is 0x34 too: looked
		 * for by size and ref alone, the texture whose ref is 0x34
		 * was found a word early, and in the starts where
		 * CoreAnimation drew into that one the same happened.
		 */
		{
			uint32_t o, oplen = len - 16 - RES_ARGS, sz;

			td = nil;
			for (o = TEX_OP_PREFIX; o + 8 + 32 <= oplen; o += 4) {
				sz = *(const uint32_t *)(op + o);
				if (*(const uint32_t *)(op + o + 4) != ref ||
				    (sz != 0x2c && sz != OP_TEXTURE2_SIZE))
					continue;
				if (sz == OP_TEXTURE2_SIZE &&
				    *(const uint32_t *)(op + o - 4) !=
				    OP_TEXTURE2)
					continue;
				if (sz == OP_TEXTURE2_SIZE) {
					if (o + 8 + TEXDESC2 > oplen)
						break;
					td = texture_descriptor2(op + o + 8);
				} else
					td = texture_descriptor(op + o + 8);
				break;
			}
			if (td == nil) {
				printf("darwin-display-host: texture %#x: no texture "
				    "operation in its resource's %u bytes\n",
				    ref, oplen);
				if (trace)
					hexdump("resource operation", ref, op,
					    oplen);
				return;
			}
			if (trace && o != TEX_OP_PREFIX)
				hexdump("texture prefix", ref, op, o);
			if (strstr(watch_draws, "copies") != NULL &&
			    td.mipmapLevelCount > 1) {
				printf("darwin-display-host: copies: guest %u texture %#x: "
				    "resource %u type %#x kind %u (before: %u), "
				    "length %llu, %lux%lu %lu levels, storage %lu\n",
				    gid, ref, rid, *(const uint32_t *)(p + 4),
				    kind, prev, (unsigned long long)length,
				    (unsigned long)td.width,
				    (unsigned long)td.height,
				    (unsigned long)td.mipmapLevelCount,
				    (unsigned long)td.storageMode);
				hexdump("copies: prefix", ref, op, o);
			}
		}
		mem = NULL;
		map = nil;
		/* depth and stencil lie apart in the guest's memory, and only
		 * the GPU uses them: the host's own */
		if (kind == RES_TEXTURE_PLANES)
			td.storageMode = MTLStorageModePrivate;
		/* private storage: no guest copy to follow */
		/*
		 * (kind 4: its own resource's memory when it has any --
		 * type 0x80, the client's own memory, which the kernel
		 * puts the resource on: CoreAnimation's text, 98304 bytes
		 * for a 441x53 texture -- else the one before's)
		 */
		if (td.storageMode != MTLStorageModePrivate &&
		    ((map = res_mapping(gid, rid)) != nil ||
		    (kind == RES_TEXTURE_PREV && prev != 0 &&
		    (map = res_mapping(gid, prev)) != nil))) {
			mem = (uint8_t *)(uintptr_t)map.addr;
			size = map.size;
		}
		/*
		 * The texture starts TEX_OP_OFFSET bytes into its memory:
		 * 256 for CoreAnimation's text on its own memory (read
		 * from 0, the text was 64 pixels to the right and its last
		 * letter cut), 0 for the others seen.
		 */
		if (!texture_made(gid, ref, td, mem, size,
		    mem != NULL ? *(const uint32_t *)(op + TEX_OP_OFFSET) : 0,
		    *(const uint64_t *)(op + TEX_OP_BPR), 0, map))
			fprintf(stderr, "darwin-display-host: texture %#x NOT made\n",
			    ref);
		else
			texture_of_resource(gid, ref, rid);
		return;
	case RES_SURFACE_TEXTURE:
		break;
	default:
		if (kind != 0) {
			static uint64_t said;

			if ((said & 1ULL << (kind % 64)) == 0)
				printf("darwin-display-host: resource %u: kind %u not "
				    "handled\n", rid, kind);
			said |= 1ULL << (kind % 64);
		}
		return;
	}
	if (*(const uint32_t *)(p + 4) != RES_IOSURFACE ||
	    (*(const uint32_t *)op != OP_IOSURFACE_TEXTURE &&
	    *(const uint32_t *)op != OP_IOSURFACE_TEXTURE2) ||
	    len < 16 + RES_ARGS + (*(const uint32_t *)op ==
	    OP_IOSURFACE_TEXTURE2 ? 0x38 : 0x30))
		return;
	ref = *(const uint32_t *)(op + 8);
	/*
	 * The surface and, after it, the plane (of a planar surface: the
	 * CMPhoto tiles of a HEIC wallpaper are Y and CbCr planes; the op's
	 * last word says the same)
	 */
	sid = *(const uint32_t *)(in + RES_ARG_SURFACE);
	plane = *(const uint32_t *)(in + RES_ARG_SURFACE + 4);
	td = *(const uint32_t *)op == OP_IOSURFACE_TEXTURE2 ?
	    texture_descriptor2(op + 12) : texture_descriptor(op + 12);
	sin[0] = sid;
	sin[1] = plane;
	sout[5] = 0;
	if ((map = ((PVSurfaceMemory *)surfmems[@(sid)]).map) != nil) {
		/* mapped for an earlier texture: PVSurfaceMemory */
		addr = map.addr;
		msize = map.size;
	}
	if (host_call(HOST_SELECT_SURFACE, sin, 2, sout, n, NULL, NULL) !=
	    KERN_SUCCESS || (map == nil &&
	    io_connect_map_memory_into_task(host, 0,
	    mach_task_self(), &addr, &msize, 1) != KERN_SUCCESS) ||
	    sout[5] + sout[3] * td.height > msize) {
		fprintf(stderr, "darwin-display-host: texture %#x: surface %u plane %u "
		    "not mapped\n", ref, sid, plane);
		if (map == nil && addr != 0)
			(void)mach_vm_deallocate(mach_task_self(), addr,
			    msize);
		ntexfail++;
		return;
	}
	/* the mapping stays while the texture is on it */
	if (map == nil) {
		map = [PVResMap new];
		map.addr = addr;
		map.size = msize;
	}
	if (trace)
		printf("darwin-display-host: texture %#x: surface %u%s, %llux%llu, "
		    "format %lu; the texture %lux%lu, the surface's rows %llu "
		    "bytes, format %#llx\n", ref, sid,
		    plane != 0 ? " plane 1+" : "",
		    sout[1], sout[2], (unsigned long)td.pixelFormat,
		    (unsigned long)td.width, (unsigned long)td.height,
		    sout[3], sout[4]);
	if (!texture_made(gid, ref, td, (uint8_t *)addr, msize, sout[5],
	    sout[3], sid, map))
		fprintf(stderr, "darwin-display-host: texture %#x NOT made\n", ref);
	else {
		PVTexture *t = textures[obj_key(gid, ref)];

		t.surfWidth = (uint32_t)sout[1];
		t.surfHeight = (uint32_t)sout[2];
		t.surfFormat = (uint32_t)sout[4];
		texture_of_resource(gid, ref, rid);
	}
}

/*
 * 0x1001 (darwin.ko's, trap 1): guest resource {u32 ID} deleted.  Our
 * mapping of it and what it made (a buffer, a texture) are let go, if
 * the ref is still theirs; the memory is unmapped when the GPU work that
 * still uses it completes (PVResMap).  Completed (nq 1) when this
 * returns: darwin.ko keeps the resource selectable until then.
 */
static void
resource_deleted(uint32_t gid, const uint8_t *p, uint32_t len)
{
	NSNumber *rk, *ok;
	PVBuffer *b;
	PVTexture *t;

	if (len < 4)
		return;
	rk = obj_key(gid, *(const uint32_t *)p);
	[resmaps removeObjectForKey:rk];
	if ((ok = resobjs[rk]) != nil) {
		[resobjs removeObjectForKey:rk];
		/* a ref the guest has given to something newer stays */
		if ((b = buffers[ok]) != nil && b.rid == KEY_REF(rk))
			[buffers removeObjectForKey:ok];
		if ((t = textures[ok]) != nil && t.rid == KEY_REF(rk))
			texture_dropped(ok);
	}
	nresdeleted++;
}

/*
 * 0x1002 (darwin.ko's): guest gid closed its device (its process exited,
 * or let the device go).  It deletes nothing on the way out, so all it
 * made goes here: mappings of its memory, textures, buffers, pipelines,
 * functions, samplers, depth-stencil states.  Without this a host kept
 * every exited client's
 * memory mapped, and so alive, for as long as it ran.
 */
static unsigned nguestsgone;

static void
guest_gone(uint32_t gid)
{
	for (NSMutableDictionary *d in @[resmaps, resobjs, buffers, textures,
	    samplers, dsstates, pipelines, cpipelines, functions]) {
		NSMutableArray *keys = [NSMutableArray array];

		for (NSNumber *k in d)
			if (KEY_GID(k) == gid)
				[keys addObject:k];
		[d removeObjectsForKeys:keys];
	}
	nguestsgone++;
	if (trace)
		printf("darwin-display-host: guest %u gone; %lu mappings (%llu MB) "
		    "held now\n", gid, maps_live,
		    (unsigned long long)(maps_bytes >> 20));
}

/*
 * 0x1003 (darwin.ko's): a display swap, IOMFB SwapEnd's layers (darwin_
 * pvgpu.c, IOMFB_SWAP_FIRST): {u32 swap ID, u32 surface IDs[4], source
 * rects[4], u32 flags[4], u32[4], destination rects[4], u32 the layers set,
 * u32 the display's index (0 from a darwin.ko with one display)}.
 * Layer 0 is the display: its IOSurface is made a buffer of the window once
 * (pvgpudisplay.c; the guest's own memory, no copy) and shown when the GPU
 * work submitted before the swap is done -- an empty command buffer behind
 * it on the queue says when.  The pointer (layer 1, WindowServer's
 * hardware cursor) is a buffer with alpha over it, shown at its rect.
 */
#define	SWAP_SURFACES	4
#define	SWAP_SRC	0x14	/* rects {x, y, w, h}, a layer each */
#define	SWAP_DST	0x74	/* rects {x, y, w, h}, a layer each */
#define	SWAP_SET	0xb4
#define	SWAP_LEN	0xb8
#define	SWAP_DISPLAY	0xb8
#define	SURFACE_BGRA	0x42475241

static id<MTLCommandQueue> queue;	/* all GPU work, in order */
static bool display_on;			/* a window (not PVGPU_NODISPLAY) */
static unsigned nswaps, nswapsurfaces, nswapfail;
static unsigned ninput, ninputfail;

/*
 * The built-in display's window was asked to close, which is the guest's
 * agent's to do (eclipse-darwin-display-agent).  The agent is the login session's: at macOS's
 * login window, and while macOS starts, there is none, and the window could
 * not be closed.  So when the window is still there after CLOSE_SECS and no
 * agent runs, this ends, and with it the session (apple-open's idle_check).
 *
 * (Whether the request was taken says less: an agent that was busy hadn't
 * yet, and a read of compat.darwin.pvgpu_cursor to find out took the next
 * request from it.  Closing the window twice ended macOS, with all that was
 * open in it.)
 */
#define	CLOSE_SECS	2
#define	AGENT		"eclipse-darwin-disp"	/* what the kernel keeps */

/* Whether the agent runs; true as well if that can't be told. */
static bool
agent_runs(void)
{
	char name[64];
	pid_t *pids;
	int i, n;
	bool runs = false;

	n = proc_listallpids(NULL, 0);
	if (n <= 0 || (pids = calloc(n + 256, sizeof(*pids))) == NULL)
		return (true);
	n = proc_listallpids(pids, (n + 256) * sizeof(*pids));
	for (i = 0; i < n && !runs; i++)
		runs = proc_name(pids[i], name, sizeof(name)) > 0 &&
		    strncmp(name, AGENT, sizeof(AGENT) - 1) == 0;
	free(pids);
	return (runs || n <= 0);
}

static void *
close_unheard(void *arg)
{

	(void)arg;
	sleep(CLOSE_SECS);
	if (pvd_is_open(0) && !agent_runs()) {
		printf("darwin-display-host: closed with no agent in macOS: ending\n");
		stop = 1;
	}
	return (NULL);
}

/*
 * A window's input, to the guest's pointer and keyboard (darwin.ko): the
 * kind, its three values and the window's display.
 */
static void
display_input(uint32_t disp, uint32_t kind, int64_t a, int64_t b, int64_t c)
{
	uint64_t in[5] = { kind, (uint64_t)a, (uint64_t)b, (uint64_t)c, disp };
	kern_return_t kr;

	/* (the window's own events go to the guest's agent, as input does) */
	if (trace && kind >= PVD_INPUT_FOCUS)
		printf("darwin-display-host: display %u: its window %s (%lld, %lld)\n",
		    disp, kind == PVD_INPUT_FOCUS ? "has the keyboard" :
		    kind == PVD_INPUT_CLOSE ? "was asked to close" :
		    "was given a size", (long long)a, (long long)b);
	kr = host_call(HOST_INPUT, in, 5, NULL, 0, NULL, NULL);
	ninput++;
	if (kr != KERN_SUCCESS && ninputfail++ == 0)
		fprintf(stderr, "darwin-display-host: display: input to the guest: 0x%x "
		    "(an older darwin.ko?)\n", kr);
	if (kind == PVD_INPUT_CLOSE && disp == 0) {
		pthread_t t;

		if (pthread_create(&t, NULL, close_unheard, NULL) == 0)
			pthread_detach(t);
	}
}

/*
 * IOSurface sid mapped here, *addrp for *sizep bytes (the caller lets it
 * go); geo: darwin.ko's answer (1 width, 2 height, 3 bytes a row, 4
 * format, 5 the pixels' offset).  Selecting a surface is this thread's.
 */
static bool
surface_map(uint32_t sid, mach_vm_address_t *addrp, mach_vm_size_t *sizep,
    uint64_t geo[6])
{
	uint64_t sin[2] = { sid, 0 };

	*addrp = 0;
	*sizep = 0;
	geo[5] = 0;
	return (host_call(HOST_SELECT_SURFACE, sin, 2, geo, 6, NULL, NULL) ==
	    KERN_SUCCESS && io_connect_map_memory_into_task(host, 0,
	    mach_task_self(), addrp, sizep, 1) == KERN_SUCCESS);
}

/*
 * Whether a BGRA frame has nothing on it: its middle row (the logo's) and
 * the row at 90% (macOS's progress bar's) black, every 8th pixel.
 */
static bool
surface_blank(const uint8_t *px, uint32_t stride, uint32_t w, uint32_t h)
{
	const uint32_t rows[2] = { h / 2, h * 9 / 10 };
	const uint32_t *row;
	uint32_t x;
	int i;

	if (w == 0 || h == 0 || stride < w * 4)
		return (false);
	for (i = 0; i < 2; i++) {
		row = (const uint32_t *)(px + (size_t)rows[i] * stride);
		for (x = 0; x < w; x += 8)
			if ((row[x] & 0xffffff) != 0)
				return (false);
	}
	return (true);
}

/* IOSurface sid a buffer of the window's (once); false if it can't be */
static bool
display_buffer(uint32_t sid, bool alpha)
{
	uint64_t sout[6];
	mach_vm_address_t addr = 0;
	mach_vm_size_t msize = 0;

	if (pvd_has(sid))
		return (true);
	if (!surface_map(sid, &addr, &msize, sout)) {
		if (nswapfail++ == 0)
			fprintf(stderr, "darwin-display-host: display: surface %u not "
			    "mapped\n", sid);
		return (false);
	}
	if (sout[4] != SURFACE_BGRA || sout[5] + sout[3] * sout[2] > msize ||
	    pvd_surface(sid, (void *)addr, msize, sout[5], (uint32_t)sout[3],
	    (uint32_t)sout[1], (uint32_t)sout[2], alpha) != 0) {
		if (nswapfail++ == 0)
			fprintf(stderr, "darwin-display-host: display: surface %u (%llux%llu, "
			    "format %#llx, rows %llu, at %#llx of %llu bytes) not "
			    "shown\n", sid, sout[1], sout[2], sout[4], sout[3],
			    sout[5], (unsigned long long)msize);
		(void)mach_vm_deallocate(mach_task_self(), addr, msize);
		return (false);
	}
	/* the buffer holds the pages; our mapping isn't needed */
	(void)mach_vm_deallocate(mach_task_self(), addr, msize);
	nswapsurfaces++;
	if (trace)
		printf("darwin-display-host: display: surface %u (%llux%llu%s) is a "
		    "buffer\n", sid, sout[1], sout[2], alpha ? ", alpha" : "");
	return (true);
}

static void
display_swap(const uint8_t *p, uint32_t len)
{
	uint32_t set, sid, psid, disp;
	struct pvd_rect from, to;
	bool ptr;
	id<MTLCommandBuffer> cb;

	if (!display_on || len < SWAP_LEN)
		return;
	nswaps++;
	disp = len >= SWAP_DISPLAY + 4 ?
	    *(const uint32_t *)(p + SWAP_DISPLAY) : 0;
	set = *(const uint32_t *)(p + SWAP_SET);
	/* a layer not set: what it shows stays */
	sid = (set & 1) != 0 ? *(const uint32_t *)(p + SWAP_SURFACES) : 0;
	if (sid != 0 && !display_buffer(sid, false))
		sid = 0;
	/* the pointer (layer 1): surface 0 hides it */
	ptr = (set & 2) != 0;
	psid = *(const uint32_t *)(p + SWAP_SURFACES + 4);
	memcpy(&from, p + SWAP_SRC + sizeof(from), sizeof(from));
	memcpy(&to, p + SWAP_DST + sizeof(to), sizeof(to));
	if (ptr && psid != 0 && !display_buffer(psid, true))
		ptr = false;
	/* PVGPU_TRACE: the pointer layer, as WindowServer moves it */
	if (trace && ptr) {
		static int32_t last[8];
		int32_t now[8] = { (int32_t)psid, to.x, to.y, to.w, to.h,
		    from.x, from.y, (int32_t)disp };

		if (memcmp(now, last, sizeof(now)) != 0) {
			memcpy(last, now, sizeof(now));
			printf("darwin-display-host: display %u: pointer layer: surface %u "
			    "at %d,%d %dx%d, from %d,%d\n", disp, psid, to.x,
			    to.y, to.w, to.h, from.x, from.y);
		}
	}
	if (sid == 0 && !ptr)
		return;
	/*
	 * While the start-up placeholder shows (pvd_placeholder), a frame
	 * with nothing on it (WindowServer's first, black) isn't shown: the
	 * placeholder stays until one with something (half a second of black
	 * between it and macOS's logo screen otherwise).  The frame is looked
	 * at once the GPU is done with it, mapped here (the surface selection
	 * is this thread's) and let go there.
	 */
	mach_vm_address_t blank_addr = 0;
	mach_vm_size_t blank_size = 0;
	uint64_t geo[6];
	uint32_t blank_stride = 0, blank_w = 0, blank_h = 0;
	uint64_t blank_off = 0;
	if (sid != 0 && pvd_placeholder(disp)) {
		if (!surface_map(sid, &blank_addr, &blank_size, geo) ||
		    geo[4] != SURFACE_BGRA ||
		    geo[5] + geo[3] * geo[2] > blank_size) {
			if (blank_addr != 0)
				(void)mach_vm_deallocate(mach_task_self(),
				    blank_addr, blank_size);
			blank_addr = 0;
		} else {
			blank_off = geo[5];
			blank_stride = (uint32_t)geo[3];
			blank_w = (uint32_t)geo[1];
			blank_h = (uint32_t)geo[2];
		}
	}
	cb = [queue commandBuffer];
	const uint64_t t0 = times != NULL ? ct_now() : 0;
	[cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
		bool blank = false;

		(void)done;
		if (blank_addr != 0) {
			blank = surface_blank((const uint8_t *)blank_addr +
			    blank_off, blank_stride, blank_w, blank_h);
			(void)mach_vm_deallocate(mach_task_self(), blank_addr,
			    blank_size);
		}
		if (sid != 0 && !blank)
			pvd_show(disp, sid);
		if (ptr)
			pvd_pointer(disp, psid, from, to);
		if (times != NULL)
			fprintf(times, "W %.3f %u %u %u %.3f\n", t0 / 1e6, disp,
			    sid, ptr ? psid : 0, (ct_now() - t0) / 1e6);
	}];
	[cb commit];
}

/*
 * 0x1004 (darwin.ko's): a display plugged in or resized, {u32 index, width,
 * height[, from + 1]}, or unplugged (width 0): its window opens (display
 * from's, if it has one, becomes it: pvd_adopt), takes the size, or
 * closes.  In its place among the swaps, so a display's first swap finds
 * its window.
 */
static void
display_state(const uint8_t *p, uint32_t len)
{
	const uint32_t *m = (const uint32_t *)p;

	if (!display_on || len < 12)
		return;
	printf("darwin-display-host: display %u: %ux%u\n", m[0], m[1], m[2]);
	if (m[1] == 0)
		pvd_close(m[0]);
	else if (len >= 16 && m[3] != 0 &&
	    pvd_adopt(m[0], m[3] - 1, m[1], m[2]) == 0)
		return;
	else if (pvd_open(m[0], m[1], m[2]) != 0)
		fprintf(stderr, "darwin-display-host: display %u: no window\n", m[0]);
}

/*
 * 0x100, a texture with no memory of its own (memoryless or private):
 * {u32 ref, then {u32 1, u32 0x2c, u32 ref, the texture descriptor}}.
 */
static void
texture_object(uint32_t gid, const uint8_t *p, uint32_t len)
{
	uint32_t ref, type;

	if (len < 16 + 32)
		return;
	type = *(const uint32_t *)(p + 4);
	/*
	 * A texture in a heap (-[PGSerializer newTextureWithDescriptor:heap:
	 * offset:useOffset:allocator:]): {u32 0x15 or 0x38, u32 size, u32
	 * ref, u32 the heap's ref, the first or second descriptor, u32
	 * flags, u64 offset}.  The host's own texture, private: what a heap
	 * is for here is render targets (CoreAnimation's transient
	 * surfaces), which only the GPU touches.
	 */
	if ((type == OP_HEAP_TEXTURE && len >= 4 + 0x3c) ||
	    (type == OP_HEAP_TEXTURE2 && len >= 4 + 0x44)) {
		MTLTextureDescriptor *td = type == OP_HEAP_TEXTURE2 ?
		    texture_descriptor2(p + 20) : texture_descriptor(p + 20);

		ref = *(const uint32_t *)p;
		if (trace)
			printf("darwin-display-host: texture %#x in heap %#x: %lux%lu, "
			    "format %lu, %lu levels\n", ref,
			    *(const uint32_t *)(p + 16), (unsigned long)td.width,
			    (unsigned long)td.height,
			    (unsigned long)td.pixelFormat,
			    (unsigned long)td.mipmapLevelCount);
		(void)texture_made(gid, ref, td, NULL, 0, 0, 0, 0, nil);
		return;
	}
	if (type != OP_TEXTURE && (type != OP_TEXTURE2 || len < 16 + TEXDESC2)) {
		static uint64_t said;

		if (type < 64 && (said & (1ULL << type)) == 0) {
			said |= 1ULL << type;
			printf("darwin-display-host: texture operation %#x not handled\n",
			    type);
			hexdump("texture operation", *(const uint32_t *)p, p,
			    MIN(len, 96));
		}
		return;
	}
	ref = *(const uint32_t *)p;
	if (trace) {
		MTLTextureDescriptor *td = type == OP_TEXTURE2 ?
		    texture_descriptor2(p + 16) : texture_descriptor(p + 16);

		printf("darwin-display-host: texture %#x: %lux%lu, format %lu, %lu levels, "
		    "storage %lu, usage %#lx\n", ref, (unsigned long)td.width,
		    (unsigned long)td.height, (unsigned long)td.pixelFormat,
		    (unsigned long)td.mipmapLevelCount,
		    (unsigned long)td.storageMode, (unsigned long)td.usage);
		hexdump("texture made", ref, p, MIN(len, 80));
	}
	(void)texture_made(gid, ref, type == OP_TEXTURE2 ?
	    texture_descriptor2(p + 16) : texture_descriptor(p + 16), NULL, 0,
	    0, 0, 0, nil);
}

/*
 * 0x105, a texture on another object: {u32, u32 ref, then the operation}
 * (one word more than 0x100's).  Read from Safari's and CoreImage's:
 *   0x37 (0x48 bytes), a texture on a buffer: {u32 0x37, u32 0x48, u32
 *     ref, u32 the buffer's ref, u64 offset, u64 bytes per row, the second
 *     descriptor}; 9 (0x40) the same with the first.  It is made on the
 *     buffer's guest memory, as a buffer-backed resource's texture is.
 *   0x1b (0x38), a view of a texture: {u32 0x1b, u32 0x38, u32 ref, u32
 *     the texture's ref, u16 pixel format, u16 texture type, u64 level
 *     start, u64 level count, u64 slice start, u64 slice count, u8[4]
 *     swizzle}.
 *   a texture of its own or in a heap: as 0x100's.
 * Unanswered, none of these textures existed on the host, and every
 * render pass drawing into one was dropped ("no texture"): Safari's pages
 * came out with holes and stray blocks.
 */
#define	OP_BUFFER_TEXTURE	9
#define	OP_BUFFER_TEXTURE2	0x37
#define	OP_TEXTURE_VIEW		0x1b

static void
texture_view(uint32_t gid, const uint8_t *p, uint32_t len)
{
	const uint8_t *op = p + 8;
	uint32_t ref, type, parent;
	MTLTextureDescriptor *td;
	PVTexture *pt, *t;
	PVBuffer *b;
	id<MTLTexture> tex;

	if (len < 8 + 16)
		return;
	ref = *(const uint32_t *)(p + 4);
	type = *(const uint32_t *)op;
	parent = *(const uint32_t *)(op + 12);
	if ((type == OP_BUFFER_TEXTURE2 && len >= 8 + 32 + TEXDESC2) ||
	    (type == OP_BUFFER_TEXTURE && len >= 8 + 0x40)) {
		td = type == OP_BUFFER_TEXTURE2 ? texture_descriptor2(op + 32) :
		    texture_descriptor(op + 32);
		if ((b = buffers[obj_key(gid, parent)]) == nil) {
			printf("darwin-display-host: texture %#x on buffer %#x: no such "
			    "buffer\n", ref, parent);
			return;
		}
		if (trace)
			printf("darwin-display-host: texture %#x on buffer %#x: %lux%lu, "
			    "format %lu, at %llu, %llu bytes per row\n", ref,
			    parent, (unsigned long)td.width,
			    (unsigned long)td.height,
			    (unsigned long)td.pixelFormat,
			    *(const unsigned long long *)(op + 16),
			    *(const unsigned long long *)(op + 24));
		(void)texture_made(gid, ref, td, b.bytes, b.map.size,
		    *(const uint64_t *)(op + 16), *(const uint64_t *)(op + 24), 0,
		    b.map);
		return;
	}
	if (type == OP_TEXTURE_VIEW && len >= 8 + 0x38) {
		const uint8_t *sw = op + 52;

		if ((pt = textures[obj_key(gid, parent)]) == nil ||
		    pt.texture == nil) {
			printf("darwin-display-host: view %#x of texture %#x: no such "
			    "texture%s\n", ref, parent,
			    pt != nil ? " (memoryless)" : "");
			return;
		}
		tex = [pt.texture
		    newTextureViewWithPixelFormat:*(const uint16_t *)(op + 16)
		    textureType:*(const uint16_t *)(op + 18)
		    levels:NSMakeRange(*(const uint64_t *)(op + 20),
		    *(const uint64_t *)(op + 28))
		    slices:NSMakeRange(*(const uint64_t *)(op + 36),
		    *(const uint64_t *)(op + 44))
		    swizzle:MTLTextureSwizzleChannelsMake(sw[0], sw[1], sw[2],
		    sw[3])];
		if (tex == nil) {
			printf("darwin-display-host: view %#x of texture %#x (format %u, "
			    "type %u): not made\n", ref, parent,
			    *(const uint16_t *)(op + 16),
			    *(const uint16_t *)(op + 18));
			ntexfail++;
			return;
		}
		t = [PVTexture new];
		t.texture = tex;
		/*
		 * A view of a copied texture is that copy: what is drawn into
		 * the view goes back to the guest as the texture's, and the
		 * guest's memory comes in through it.  Before, a draw into the
		 * view never went back, and the texture's next use copied the
		 * guest's (empty) memory over it: the Dock's icons were blank.
		 */
		t.parent = pt.parent != nil ? pt.parent : pt.copied ? pt : nil;
		t.firstLevel = pt.firstLevel +
		    (uint32_t)*(const uint64_t *)(op + 20);
		if (strstr(watch_draws, "copies") != NULL && t.parent != nil)
			printf("darwin-display-host: copies: guest %u view %#x of %#x, "
			    "levels %llu+%llu\n", gid, ref, parent,
			    *(const unsigned long long *)(op + 20),
			    *(const unsigned long long *)(op + 28));
		texture_dropped(obj_key(gid, ref));
		textures[obj_key(gid, ref)] = t;
		ntextures++;
		return;
	}
	/* a texture of its own or in a heap */
	texture_object(gid, p + 4, len - 4);
}

/*
 * 0x101 type 3, a sampler: {u32 ref, then {u32 3, u32 0x24, u32 ref, u64
 * bits, float lodMinClamp, float lodMaxClamp, ...}}.  The bits, from
 * newSamplerStateWithDescriptor:allocator: and the descriptor's own
 * bitfield: 0-1 minFilter, 2-3 magFilter, 4 lodAverage (iOS only), 5-7
 * compareFunction, 8-10/12-14/16-18 s/t/r address modes, 24-25
 * mipFilter, 26-30 maxAnisotropy, 31 normalizedCoordinates, 33-34
 * borderColor.
 */
static void
sampler_object(uint32_t gid, const uint8_t *p, uint32_t len)
{
	MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
	id<MTLSamplerState> s;
	uint64_t b;

	if (len < 4 + 0x24)
		return;
	b = *(const uint64_t *)(p + 16);
	sd.minFilter = b & 3;
	sd.magFilter = (b >> 2) & 3;
	sd.compareFunction = (b >> 5) & 7;
	sd.sAddressMode = (b >> 8) & 7;
	sd.tAddressMode = (b >> 12) & 7;
	sd.rAddressMode = (b >> 16) & 7;
	sd.mipFilter = (b >> 24) & 3;
	sd.maxAnisotropy = MAX(1, (b >> 26) & 0x1f);
	sd.normalizedCoordinates = (b >> 31) & 1;
	sd.borderColor = (b >> 33) & 3;
	sd.lodMinClamp = *(const float *)(p + 24);
	sd.lodMaxClamp = *(const float *)(p + 28);
	if ((s = [device newSamplerStateWithDescriptor:sd]) == nil) {
		fprintf(stderr, "darwin-display-host: sampler %#x NOT made\n",
		    *(const uint32_t *)p);
		return;
	}
	samplers[obj_key(gid, *(const uint32_t *)p)] = s;
	nsamplers++;
	if (sdescs == nil)
		sdescs = [NSMutableDictionary dictionary];
	sdescs[obj_key(gid, *(const uint32_t *)p)] = [NSString stringWithFormat:
	    @"bits %#llx: min %lu mag %lu mip %lu, address %lu %lu, lod %g-%g, "
	    "aniso %lu, %s", (unsigned long long)b, (unsigned long)sd.minFilter,
	    (unsigned long)sd.magFilter, (unsigned long)sd.mipFilter,
	    (unsigned long)sd.sAddressMode, (unsigned long)sd.tAddressMode,
	    sd.lodMinClamp, sd.lodMaxClamp, (unsigned long)sd.maxAnisotropy,
	    sd.normalizedCoordinates ? "normalized" : "pixel"];
}

/*
 * A stencil face (-[PGSerializer newDepthStencilStateWithDescriptor:
 * allocator:]'s helper, 12 bytes): u32 {bits 0-2 stencilCompareFunction,
 * 3-5 stencilFailureOperation, 6-8 depthFailureOperation, 9-11
 * depthStencilPassOperation}, u32 readMask, u32 writeMask.
 */
static MTLStencilDescriptor *
stencil_descriptor(const uint8_t *p)
{
	MTLStencilDescriptor *s = [MTLStencilDescriptor new];
	uint32_t b = *(const uint32_t *)p;

	s.stencilCompareFunction = b & 7;
	s.stencilFailureOperation = (b >> 3) & 7;
	s.depthFailureOperation = (b >> 6) & 7;
	s.depthStencilPassOperation = (b >> 9) & 7;
	s.readMask = *(const uint32_t *)(p + 4);
	s.writeMask = *(const uint32_t *)(p + 8);
	return (s);
}

/*
 * 0x101 type 4, a depth-stencil state: {u32 ref, then {u32 4, u32 0x28, u32
 * ref, u32 bits, front face (12 bytes), back face (12 bytes)}}.  The bits:
 * 0-2 depthCompareFunction, 3 depthWriteEnabled, 4 a front face, 5 a back
 * face (each nil in the descriptor without).  RenderBox (SwiftUI's
 * renderer: the menu bar's items) clips its paths with the stencil; without
 * the state every masked shape was drawn whole.
 */
static void
depth_stencil_object(uint32_t gid, const uint8_t *p, uint32_t len)
{
	MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new];
	id<MTLDepthStencilState> s;
	uint32_t b;

	if (len < 4 + 0x28)
		return;
	b = *(const uint32_t *)(p + 16);
	dd.depthCompareFunction = b & 7;
	dd.depthWriteEnabled = (b >> 3) & 1;
	if (b & 0x10)
		dd.frontFaceStencil = stencil_descriptor(p + 20);
	if (b & 0x20)
		dd.backFaceStencil = stencil_descriptor(p + 32);
	if ((s = [device newDepthStencilStateWithDescriptor:dd]) == nil) {
		fprintf(stderr, "darwin-display-host: depth-stencil state %#x NOT made\n",
		    *(const uint32_t *)p);
		return;
	}
	if (sdescs == nil)
		sdescs = [NSMutableDictionary dictionary];
	/* (the watch's; keyed apart from the samplers by DS_KEY) */
	sdescs[DS_KEY(gid, *(const uint32_t *)p)] = [NSString
	    stringWithFormat:@"bits %#x front %#x/%#x/%#x back %#x/%#x/%#x", b,
	    *(const uint32_t *)(p + 20), *(const uint32_t *)(p + 24),
	    *(const uint32_t *)(p + 28), *(const uint32_t *)(p + 32),
	    *(const uint32_t *)(p + 36), *(const uint32_t *)(p + 40)];
	if (trace)
		printf("darwin-display-host: depth-stencil state %#x: bits %#x, front "
		    "%#x/%#x/%#x, back %#x/%#x/%#x\n", *(const uint32_t *)p, b,
		    *(const uint32_t *)(p + 20), *(const uint32_t *)(p + 24),
		    *(const uint32_t *)(p + 28), *(const uint32_t *)(p + 32),
		    *(const uint32_t *)(p + 36), *(const uint32_t *)(p + 40));
	dsstates[obj_key(gid, *(const uint32_t *)p)] = s;
	ndsstates++;
}

/*
 * 0x10a, a compute pipeline (the "second part"; no 0x101 comes for one):
 * 56 bytes, u32 words {5, 0, ?, 0, 6, ref, ...}, the kernel function's
 * ref in the byte at 51 (VideoToolbox's VTMTSComputeFunction: refs 9 and
 * 5 there, each right after its 0x104).  Word 5 is the ref 0xd0 selects.
 */
static void
compute_pipeline(uint32_t gid, const uint8_t *p, uint32_t len)
{
	id<MTLFunction> fn;
	id<MTLComputePipelineState> ps;
	NSError *err = nil;
	uint32_t ref, fref = 0;

	uint64_t rsize, roff;
	uint32_t *reply;

	if (len < 56)
		return;
	ref = *(const uint32_t *)(p + 20);
	/*
	 * The descriptor, serialized as a render pipeline's (ser_node), at
	 * 48: key 0 the function's ref, 2 the label (a string), 1 and 10
	 * options.  With only the function it is {1, 0, 4, ref}, and the
	 * ref was read at 51; a descriptor with a label has other fields
	 * first, and the Language Chooser's kernels (CoreImage's, labelled)
	 * were all "function 0x19 unknown": its window was never drawn.
	 */
	{
		struct ser_node n;

		if (ser_node(p, len, 48, &n) && ser_has(&n, 0))
			fref = (uint32_t)n.v[0];
		else
			memcpy(&fref, p + 51, 3);
	}
	/* the reply area, zeroed first: no answer reads as zeros, not junk */
	roff = *(const uint64_t *)(p + 8);
	reply = (uint32_t *)res_map(gid, *(const uint32_t *)p, &rsize);
	if (reply != NULL && roff + 48 <= rsize) {
		reply = (uint32_t *)((uint8_t *)reply + roff);
		memset(reply, 0, 48);
	} else {
		printf("darwin-display-host: compute pipeline %#x: no reply area "
		    "(resource %u + %#llx)\n", ref, *(const uint32_t *)p,
		    (unsigned long long)roff);
		reply = NULL;
	}
	fn = lookup(functions, gid, fref);
	if (fn == nil || fn.functionType != MTLFunctionTypeKernel) {
		fprintf(stderr, "darwin-display-host: compute pipeline %#x: function "
		    "%#x %s\n", ref, fref, fn == nil ? "unknown" :
		    "not a kernel");
		npipefail++;
		return;
	}
	NSValue *ckey = [NSValue valueWithPointer:(__bridge const void *)fn];
	id cached = cpcache[ckey];
	if (cached != nil) {
		ps = cached == [NSNull null] ? nil : cached;
		ncpcached++;
	} else {
		uint64_t t0 = ct_now();

		ps = [device newComputePipelineStateWithFunction:fn
		    error:&err];
		ct_add(CT_COMPUTE, t0, fn.name.UTF8String);
		cpcache[ckey] = ps != nil ? (id)ps : (id)[NSNull null];
		printf("darwin-display-host: compute pipeline %#x %s: %s%s%s\n", ref,
		    ps != nil ? "made" : "NOT made", fn.name.UTF8String,
		    ps == nil ? ": " : "",
		    ps == nil ? err.localizedDescription.UTF8String : "");
	}
	if (ps == nil) {
		npipefail++;
		return;
	}
	cpipelines[obj_key(gid, ref)] = ps;
	npipes++;
	/* {key, value}: 1 max threads, 2 a flag, 3 width, 4 threadgroup
	 * memory (-[AppleParavirtComputePipelineState parseReply:]) */
	if (reply != NULL) {
		const uint32_t r[12] = {
			1, (uint32_t)ps.maxTotalThreadsPerThreadgroup,
			2, 0,
			3, (uint32_t)ps.threadExecutionWidth,
			4, (uint32_t)ps.staticThreadgroupMemoryLength,
		};

		memcpy(reply, r, sizeof(r));
		if (trace)
			printf("darwin-display-host:   reply: %u threads, width %u, %u "
			    "bytes threadgroup memory\n", r[1], r[5], r[7]);
	}
}

/*
 * The watch's: the library of a function whose name has the watch's text,
 * as the guest sent it, as /var/tmp/pvgpu-watch/NAME.metallib (for
 * air2nir --ll; RenderBox and CoreAnimation make their shaders as they
 * go), once a name.
 */
static void
watch_library(NSString *name, NSData *code)
{
	const bool snap = strncmp(watch_draws, "snap:", 5) == 0;
	char path[512];

	if (watch_draws[0] == '\0' || name == nil ||
	    ![name containsString:@(watch_draws + (snap ? 5 : 0))])
		return;
	snprintf(path, sizeof(path), "/var/tmp/pvgpu-watch/%s.metallib",
	    name.UTF8String);
	if (access(path, F_OK) == 0)
		return;
	mkdir("/var/tmp/pvgpu-watch", 0755);
	[code writeToFile:@(path) atomically:NO];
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
		fprintf(stderr, "darwin-display-host: function %#x: no code (resource "
		    "%u, %#llx + %#llx)\n", ref, res, off, size);
		nlibfail++;
		return;
	}
	/*
	 * The same code again (each process loads the frameworks' shaders
	 * itself: RenderBox's in the Dock, Control Center, the icon renderer
	 * ...): its functions as made the first time, the same objects, so
	 * the pipelines made of them are found in the caches below too.
	 */
	NSArray *made = libcache[code];
	if (made != nil) {
		for (id<MTLFunction> f in made) {
			functions[obj_key(gid, ref)] = f;
			watch_library(f.name, code);
		}
		nlibcached++;
		return;
	}
	uint64_t t0 = ct_now();
	dispatch_data_t dd = dispatch_data_create(code.bytes, code.length,
	    NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
	lib = [device newLibraryWithData:dd error:&err];
	if (lib == nil) {
		fprintf(stderr, "darwin-display-host: function %#x: metallib of %llu "
		    "bytes not loaded: %s\n", ref, size,
		    err.localizedDescription.UTF8String);
		nlibfail++;
		return;
	}
	nlibs++;
	NSMutableArray *fns = [NSMutableArray array];
	for (NSString *name in lib.functionNames) {
		id<MTLFunction> f = [lib newFunctionWithName:name];

		printf("darwin-display-host: function %#x: %s %s\n", ref,
		    f != nil ? "made" : "NOT made", name.UTF8String);
		/* PVGPU_DUMP: the library as the guest sent it (NAME.metallib;
		 * CoreAnimation builds its shaders as it goes, they are in
		 * no file), for air2nir --ll */
		if (getenv("PVGPU_DUMP") != NULL) {
			char path[512];

			snprintf(path, sizeof(path), "%s/%s.metallib",
			    getenv("PVGPU_DUMP"), name.UTF8String);
			[code writeToFile:@(path) atomically:NO];
		}
		watch_library(name, code);
		if (f != nil) {
			functions[obj_key(gid, ref)] = f;
			[fns addObject:f];
			nfuncs++;
		}
	}
	libcache[code] = fns;
	ct_add(CT_LIB, t0, lib.functionNames.count != 0 ?
	    lib.functionNames[0].UTF8String : "a library");
}

/* ---- replaying a submission ---- */

/*
 * The kernel command buffer (a device shmem; the submit's arguments name
 * it first): {u32 ?, u32 first command's offset}, then commands {u32
 * type, u32 size, ...}.  Type 0x10000, an exec: {u32 count}, then {u32
 * resource ID, u32 length} each: PG command bytes in that resource, a
 * chunk {u32 total, u32 0} then commands {u32 opcode, u32 size (with this
 * header), payload}, in order.  Where the commands end is in the
 * submit's second shmem, the segment list (commands_end()).  Types 3 and
 * 4 signal an event and wait for one: darwin.ko knows the events, by the
 * command's offset (HOST_EVENT).
 */
#define	KC_EXEC		0x10000
#define	KC_SIGNAL	0x3
#define	KC_WAIT		0x4

/* PG opcodes the replay knows (darwin/pvgpu/pgops.txt) */
#define	PG_DRAW_WIDE		0x0	/* u32 type, u64 start, u64 count */
#define	PG_DRAW			0x1	/* u32 type, u16 start, u16 count */
#define	PG_DRAW_INST_WIDE	0x2	/* u64 start, count, instances, u16 type */
#define	PG_DRAW_INST		0x3	/* u16 start, count, instances, type */
#define	PG_DRAW_IDX_WIDE	0x6	/* u16 type, idx type, u32 buf, u64 n, off */
#define	PG_DRAW_IDX		0x7	/* u16 type, idx type, u32 buf, u16 n, off */
#define	PG_DRAW_IDX_INST_WIDE	0x8	/* 0x6's, then u64 instances */
#define	PG_DRAW_IDX_INST	0x9	/* 0x7's, then u16 instances */
#define	PG_RENDER_PASS		0x1a	/* the render pass descriptor (0x248) */
#define	PG_BLEND_COLOR		0x65	/* 4 floats */
#define	PG_DEPTH_STENCIL	0x68	/* u32 ref */
#define	PG_STENCIL_REF		0x77	/* u32 front, back */
#define	PG_CULL			0x6b	/* u32 mode */
#define	PG_FRAG_BUFFERS		0x6e	/* u32 first, n, {u32 ref, u64 off} */
#define	PG_FRAG_BUFFER_OFFSET	0x6f	/* u32 index, u64 offset */
#define	PG_FRAG_SAMPLERS	0x70	/* u32 first, n, u32 refs */
#define	PG_FRAG_TEXTURES	0x72	/* u32 first, n, u32 refs */
#define	PG_WINDING		0x73	/* u32 */
#define	PG_PIPELINE		0x74	/* u32 ref */
#define	PG_SCISSOR		0x75	/* u64 x, y, width, height */
#define	PG_FILL			0x7c	/* u32 */
#define	PG_VERT_BUFFERS		0x7d
#define	PG_VERT_BUFFER_OFFSET	0x7e
#define	PG_VERT_SAMPLERS	0x7f
#define	PG_FRAG_SAMPLERS_LOD	0x71	/* u32 first, n, {u32 ref, 2 floats} */
#define	PG_VERT_SAMPLERS_LOD	0x80
#define	PG_VERT_TEXTURES	0x81
#define	PG_VIEWPORT		0x82	/* doubles x, y, w, h, znear, zfar */

static const char *dumpdir;		/* PVGPU_DUMP: surfaces drawn, as PPM */
static bool trace;			/* PVGPU_TRACE: each command */
static unsigned nreplayed, nreplayfail, ndraws, ndispatches, nmipmaps;
static uint64_t ops_unknown[8];		/* opcodes < 512, noted once */

/* the submission being replayed */
static uint32_t rgid;
static id<MTLCommandBuffer> rcb;
#define	PART_PASSES	6		/* render passes in a part, render_pass */
static unsigned rcb_first_pass;		/* tm_passes when rcb was made */
static id<MTLRenderCommandEncoder> renc;
static bool rpipeline;
static uint32_t rvb1;			/* PVGPU_TRACE: vertex buffer 1, */
static uint64_t rvb1_off, rstride;	/* its offset, the pipeline's stride */
static void dump_guest_texture(PVTexture *, uint32_t);

/* PVGPU's watch (above): what this draw reads, if not said yet */
static void
watch_draw(void)
{
	NSMutableString *s;
	unsigned i;
	const bool snap = strncmp(watch_draws, "snap:", 5) == 0;

	if (watch_draws[0] == '\0' || rpname == nil ||
	    ![rpname containsString:@(watch_draws + (snap ? 5 : 0))])
		return;
	if (snap && rcolor0 != nil && nsnaps < SNAP_MAX) {
		if (rsnap == nil)
			rsnapnames = [NSMutableString string];
		rsnap = rcolor0;
		if (![rsnapnames containsString:rpname])
			[rsnapnames appendFormat:@"%@%@",
			    rsnapnames.length != 0 ? @" | " : @"", rpname];
	}
	s = [NSMutableString stringWithFormat:@"%@: pass%@", rpname,
	    rpattach != nil ? rpattach : @" ?;"];
	for (i = 0; i < 16; i++) {
		PVTexture *t = rftex[i] != 0 ? lookup(textures, rgid, rftex[i]) : nil;
		id<MTLTexture> x = t.texture;

		if (x != nil)
			[s appendFormat:@" tex%u %#x %lux%lu fmt %lu levels %lu%s%s;",
			    i, rftex[i], (unsigned long)x.width,
			    (unsigned long)x.height, (unsigned long)x.pixelFormat,
			    (unsigned long)x.mipmapLevelCount,
			    x.parentTexture != nil ? " view" : "",
			    t.copied ? " copied" : ""];
	}
	for (i = 0; i < 4; i++)
		if (rfsamp[i] != 0 && sdescs[obj_key(rgid, rfsamp[i])] != nil)
			[s appendFormat:@" samp%u %#x %@;", i, rfsamp[i],
			    sdescs[obj_key(rgid, rfsamp[i])]];
	if (pblends[obj_key(rgid, rpref)] != nil)
		[s appendFormat:@" pipeline %#x:%@", rpref,
		    pblends[obj_key(rgid, rpref)]];
	[s appendFormat:@"; depth-stencil %#x %@", rdsref,
	    sdescs[DS_KEY(rgid, rdsref)] ?: @"(none)"];
	if (watched == nil)
		watched = [NSMutableSet set];
	if ([watched containsObject:s])
		return;
	[watched addObject:s];
	printf("darwin-display-host: watch: %s\n", s.UTF8String);
	fflush(stdout);
	/* and textures 3 and 9 (CoreAnimation's img_tex_0A and noise_tex),
	 * read back by the GPU once the submission is done (watch_readback) */
	for (i = 3; i <= 9; i += 6) {
		PVTexture *t = rftex[i] != 0 ? lookup(textures, rgid, rftex[i]) : nil;

		if (t != nil) {
			if (rwatch == nil)
				rwatch = [NSMutableDictionary dictionary];
			rwatch[@(rftex[i])] = t;
		}
	}
}

/*
 * The watch's textures (BGRA8, RGBA8): blitted into shared buffers in this
 * submission, written when it is done as /var/tmp/pvgpu-watch/tex-REF.ppm
 * (colour) and tex-REF-a.pgm (alpha).
 */
static void
watch_readback(id<MTLCommandBuffer> cb)
{
	NSDictionary *want = rwatch;

	rwatch = nil;
	for (NSNumber *ref in want) {
		PVTexture *t = want[ref];
		id<MTLTexture> x = t.texture;
		const bool bgra = x.pixelFormat == MTLPixelFormatBGRA8Unorm ||
		    x.pixelFormat == MTLPixelFormatBGRA8Unorm_sRGB;
		const bool half = x.pixelFormat == MTLPixelFormatRGBA16Float;
		const uint64_t bpp = half ? 8 : 4;
		const uint32_t r = ref.unsignedIntValue;

		if (!bgra && !half && x.pixelFormat != MTLPixelFormatRGBA8Unorm)
			continue;
		/* the first three levels: a mipmapped one is sampled smaller */
		for (uint32_t lv = 0; lv < MIN(x.mipmapLevelCount, 3); lv++) {
		const uint64_t w = MAX(x.width >> lv, 1), h = MAX(x.height >> lv, 1);
		id<MTLBuffer> b;
		id<MTLBlitCommandEncoder> be;

		b = [device newBufferWithLength:bpp * w * h
		    options:MTLResourceStorageModeShared];
		if (b == nil || (be = [cb blitCommandEncoder]) == nil)
			continue;
		[be copyFromTexture:x sourceSlice:0 sourceLevel:lv
		    sourceOrigin:MTLOriginMake(0, 0, 0)
		    sourceSize:MTLSizeMake(w, h, 1) toBuffer:b
		    destinationOffset:0 destinationBytesPerRow:bpp * w
		    destinationBytesPerImage:bpp * w * h];
		[be endEncoding];
		[cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
			char path[256];
			const uint8_t *src = b.contents;
			uint8_t *px8 = malloc(4 * w * h), *px = px8;
			FILE *f, *fa;

			(void)done;
			/* RGBA16Float as 8 bits a channel, clamped */
			for (uint64_t i = 0; i < w * h; i++) {
				if (!half) {
					memcpy(px8 + 4 * i, src + 4 * i, 4);
					continue;
				}
				for (unsigned c = 0; c < 4; c++) {
					const float v = ((const __fp16 *)src)[4 * i + c];

					px8[4 * i + c] = v <= 0 ? 0 : v >= 1 ? 255 :
					    (uint8_t)(v * 255 + 0.5f);
				}
			}
			mkdir("/var/tmp/pvgpu-watch", 0755);
			snprintf(path, sizeof(path),
			    "/var/tmp/pvgpu-watch/tex-%#x-l%u.ppm", r, lv);
			f = fopen(path, "w");
			snprintf(path, sizeof(path),
			    "/var/tmp/pvgpu-watch/tex-%#x-l%u-a.pgm", r, lv);
			fa = fopen(path, "w");
			if (f == NULL || fa == NULL) {
				if (f != NULL)
					fclose(f);
				if (fa != NULL)
					fclose(fa);
				free(px8);
				return;
			}
			fprintf(f, "P6\n%llu %llu\n255\n", w, h);
			fprintf(fa, "P5\n%llu %llu\n255\n", w, h);
			for (uint64_t i = 0; i < w * h; i++, px += 4) {
				const uint8_t rgb[3] = { px[bgra ? 2 : 0], px[1],
				    px[bgra ? 0 : 2] };

				fwrite(rgb, 1, 3, f);
				fwrite(px + 3, 1, 1, fa);
			}
			fclose(f);
			fclose(fa);
			free(px8);
			printf("darwin-display-host: watch: texture %#x level %u (%llux%llu) "
			    "written\n", r, lv, w, h);
			fflush(stdout);
		}];
		}
	}
}

/* the watch's: a watched pipeline's draw call, once per distinct one */
static void
watch_call(const char *kind, uint64_t type, uint64_t start, uint64_t count,
    uint64_t instances)
{
	const bool snap = strncmp(watch_draws, "snap:", 5) == 0;
	NSString *s;

	if (watch_draws[0] == '\0' || rpname == nil ||
	    ![rpname containsString:@(watch_draws + (snap ? 5 : 0))])
		return;
	/*
	 * a traced pass: each draw's fragment buffer 0 (RenderBox's globals),
	 * and its fragment texture 0 read back when the submission is done
	 * (watch_readback: what the draw sampled, if nothing wrote it later)
	 */
	if (trace_pass) {
		PVBuffer *pb = lookup(buffers, rgid, rfb0);
		PVTexture *t = rftex[0] != 0 ? lookup(textures, rgid, rftex[0]) :
		    nil;

		if (t != nil) {
			if (rwatch == nil)
				rwatch = [NSMutableDictionary dictionary];
			rwatch[@(rftex[0])] = t;
		}

		if (pb != nil && rfb0_off < pb.length) {
			const uint32_t n = (uint32_t)MIN(pb.length - rfb0_off, 256);
			const uint8_t *live = (const uint8_t *)pb.bytes + rfb0_off;
			NSData *then = [NSData dataWithBytes:live length:n];
			const unsigned draw = rpass_draws + 1;

			hexdump("draw's fragment buffer 0 at its offset", rfb0,
			    live, n);
			/* the vertex function's buffer 0: the same globals? */
			PVBuffer *vb = lookup(buffers, rgid, rvb0);
			if (rvb0 != rfb0 || rvb0_off != rfb0_off) {
				printf("darwin-display-host: watch: vertex buffer 0 is %#x + "
				    "%#llx, fragment buffer 0 %#x + %#llx\n", rvb0,
				    (unsigned long long)rvb0_off, rfb0,
				    (unsigned long long)rfb0_off);
				if (vb != nil && rvb0_off < vb.length)
					hexdump("draw's vertex buffer 0", rvb0,
					    (const uint8_t *)vb.bytes + rvb0_off,
					    (uint32_t)MIN(vb.length - rvb0_off, 256));
			} else
				printf("darwin-display-host: watch: vertex buffer 0 the "
				    "same\n");
			/* the same bytes when the GPU is done: did the guest
			 * write them again before the draw ran? */
			[rcb addCompletedHandler:^(id<MTLCommandBuffer> done) {
				unsigned diff = 0;

				for (uint32_t i = 0; i < n; i++)
					diff += live[i] != ((const uint8_t *)
					    then.bytes)[i];
				printf("darwin-display-host: watch: draw #%u's fragment "
				    "buffer 0 at completion: %u of %u bytes "
				    "changed\n", draw, diff, n);
				if (diff != 0)
					hexdump("  now", 0, live, n);
				fflush(stdout);
			}];
		}
	}
	/* in the pass "first N REF" limits: which draw of it (from 1) */
	s = [NSString stringWithFormat:@"%@: %s%@ type %llu start %llu count %llu "
	    "instances %llu", rpname, kind, rlimited ?
	    [NSString stringWithFormat:@" #%u of a limited pass", rpass_draws] :
	    @"", (unsigned long long)type,
	    (unsigned long long)start, (unsigned long long)count,
	    (unsigned long long)instances];
	if (watched == nil)
		watched = [NSMutableSet set];
	if ([watched containsObject:s])
		return;
	[watched addObject:s];
	printf("darwin-display-host: watch: draw %s\n", s.UTF8String);
	fflush(stdout);
}

static bool
draw_ok(void)
{

	watch_draw();
	if (!rlimited) {
		rpass_draws++;
		return (true);
	}
	if (rpass_draws + 1 >= skip_lo && rpass_draws + 1 <= skip_hi) {
		rpass_draws++;
		return (false);
	}
	return (rpass_draws++ < first_draws);
}
static id<MTLComputeCommandEncoder> cenc;	/* or a compute encoder */
static id<MTLComputePipelineState> cpipeline;
static NSMutableSet *ruploaded, *rwritten;
static NSMapTable *rlevels;	/* copied PVTexture: @(mask of levels written) */

static void
note_op(uint32_t op, const char *why)
{

	if (op < 512 && (ops_unknown[op / 64] & 1ULL << (op % 64)) == 0) {
		ops_unknown[op / 64] |= 1ULL << (op % 64);
		printf("darwin-display-host: PG opcode %#x %s\n", op, why);
	}
}

static id<MTLBuffer>
use_buffer(uint32_t ref)
{
	PVBuffer *b = lookup(buffers, rgid, ref);

	if (b == nil)
		return (nil);
	/* on the guest's memory: nothing to do; a copy is refreshed */
	if (b.copied && ![ruploaded containsObject:b]) {
		memcpy(b.buffer.contents, b.bytes, b.length);
		[ruploaded addObject:b];
	}
	return (b.buffer);
}

/*
 * PVGPU_DUMP: what a small texture the guest's CPU fills (text, images:
 * its own memory, no surface) holds as a pass uses it, as
 * guest-GID-REF.ppm (its colors) and guest-GID-REF-a.pgm (its alpha, or
 * its one channel); once a second each.
 */
static void
dump_guest_texture(PVTexture *t, uint32_t ref)
{
	static time_t last[4096];
	const uint64_t w = t.texture.width, h = t.texture.height;
	const MTLPixelFormat fmt = t.texture.pixelFormat;
	const bool one = fmt == MTLPixelFormatA8Unorm ||
	    fmt == MTLPixelFormatR8Unorm;
	const bool bgra = fmt == MTLPixelFormatBGRA8Unorm ||
	    fmt == MTLPixelFormatBGRA8Unorm_sRGB;
	const bool rgba = fmt == MTLPixelFormatRGBA8Unorm ||
	    fmt == MTLPixelFormatRGBA8Unorm_sRGB;
	uint64_t x, y, lit = 0, solid = 0;
	time_t now = time(NULL);
	char path[512];
	FILE *f, *fa;

	if (t.bytes == NULL || t.surface != 0 || w * h > 1024 * 1024 ||
	    (!one && !bgra && !rgba) || last[ref % 4096] == now)
		return;
	last[ref % 4096] = now;
	snprintf(path, sizeof(path), "%s/guest-%u-%#x-a.pgm", dumpdir, rgid,
	    ref);
	if ((fa = fopen(path, "w")) == NULL)
		return;
	fprintf(fa, "P5\n%llu %llu\n255\n", w, h);
	f = NULL;
	if (!one) {
		snprintf(path, sizeof(path), "%s/guest-%u-%#x.ppm", dumpdir,
		    rgid, ref);
		if ((f = fopen(path, "w")) != NULL)
			fprintf(f, "P6\n%llu %llu\n255\n", w, h);
	}
	for (y = 0; y < h; y++)
		for (x = 0; x < w; x++) {
			const uint8_t *px = t.bytes + y * t.bytesPerRow +
			    (one ? 1 : 4) * x;
			uint8_t rgb[3] = { px[bgra ? 2 : 0], px[1],
			    px[bgra ? 0 : 2] };
			uint8_t a = one ? px[0] : px[3];

			lit += one ? a != 0 : (rgb[0] | rgb[1] | rgb[2]) != 0;
			solid += a != 0;
			fwrite(&a, 1, 1, fa);
			if (f != NULL)
				fwrite(rgb, 1, 3, f);
		}
	fclose(fa);
	if (f != NULL)
		fclose(f);
	printf("darwin-display-host: guest %u texture %#x (%llux%llu, format %lu, rows "
	    "%llu%s): %llu pixels with color, %llu with alpha\n", rgid, ref, w,
	    h, (unsigned long)fmt, (unsigned long long)t.bytesPerRow,
	    t.copied ? ", copied" : "", lit, solid);
}

/* This submission writes count levels of t (a view: of its own) from first. */
static void
texture_written(PVTexture *t, unsigned first, unsigned count)
{
	PVTexture *c = t.parent != nil ? t.parent : t;
	uint32_t mask = 0;

	[rwritten addObject:t];
	if (!c.copied)
		return;
	first += t.firstLevel;
	for (unsigned l = first; l < first + count && l < TEX_LEVELS; l++)
		mask |= 1u << l;
	[rlevels setObject:@([[rlevels objectForKey:c] unsignedIntValue] | mask)
	    forKey:c];
}

static PVTexture *
use_texture(uint32_t ref)
{
	PVTexture *t = lookup(textures, rgid, ref);
	PVTexture *c = t.parent != nil ? t.parent : t;	/* the copy, if any */

	if (c != nil && c.copied && ![ruploaded containsObject:c]) {
		[c upload];
		[ruploaded addObject:c];
		/* the watch "copies": whether the guest's memory holds anything,
		 * said when that changes */
		if (strstr(watch_draws, "copies") != NULL &&
		    c.texture.mipmapLevelCount > 1) {
			static NSMutableDictionary *was;
			const uint64_t n = c.bytesPerRow * c.texture.height;
			uint64_t nz = 0;

			for (uint64_t i = 0; i + 8 <= n; i += 64)
				nz += *(const uint64_t *)(c.bytes + i) != 0;
			if (was == nil)
				was = [NSMutableDictionary dictionary];
			if (![was[@(ref)] isEqual:@(nz != 0)]) {
				was[@(ref)] = @(nz != 0);
				printf("darwin-display-host: copies: guest %u %#x uploaded: "
				    "level 0 %s (%llu of %llu samples)\n", rgid,
				    ref, nz != 0 ? "HAS DATA" : "empty",
				    (unsigned long long)nz,
				    (unsigned long long)(n / 64));
			}
		}
	}
	if (t != nil && dumpdir != NULL)
		dump_guest_texture(t, ref);
	return (t);
}

/*
 * The watch's snapshot of a pass's colour attachment 0 (RGBA16Float,
 * BGRA8, RGBA8), copied into a buffer after the pass in its command
 * buffer and written when that is done: snap-NNNN.ppm and -a.pgm.
 */
static void
watch_snap(id<MTLCommandBuffer> cb)
{
	id<MTLTexture> x = rsnap;
	NSString *names = rsnapnames;
	const bool bgra = x.pixelFormat == MTLPixelFormatBGRA8Unorm ||
	    x.pixelFormat == MTLPixelFormatBGRA8Unorm_sRGB;
	const bool half = x.pixelFormat == MTLPixelFormatRGBA16Float;
	const uint64_t bpp = half ? 8 : 4, w = x.width, h = x.height;
	const unsigned n = nsnaps++, ndrawn = rpass_draws;
	const bool limited = rlimited;
	const uintptr_t cbid = (uintptr_t)(__bridge void *)cb;
	id<MTLBuffer> b;
	id<MTLBlitCommandEncoder> be;
	uint32_t sref = 0;

	/* the guest's ref of the attachment (to match the watch's tex refs) */
	for (NSNumber *k in textures) {
		PVTexture *t = textures[k];

		if (t.texture == x && KEY_GID(k) == rgid) {
			sref = KEY_REF(k);
			break;
		}
	}
	rsnap = nil;
	rsnapnames = nil;
	if (!bgra && !half && x.pixelFormat != MTLPixelFormatRGBA8Unorm)
		return;
	b = [device newBufferWithLength:bpp * w * h
	    options:MTLResourceStorageModeShared];
	if (b == nil || (be = [cb blitCommandEncoder]) == nil)
		return;
	[be copyFromTexture:x sourceSlice:0 sourceLevel:0
	    sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1)
	    toBuffer:b destinationOffset:0 destinationBytesPerRow:bpp * w
	    destinationBytesPerImage:bpp * w * h];
	[be endEncoding];
	[cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
		char path[256];
		const uint8_t *src = b.contents;
		uint64_t opaque = 0;
		FILE *f, *fa;

		(void)done;
		mkdir("/var/tmp/pvgpu-watch", 0755);
		snprintf(path, sizeof(path), "/var/tmp/pvgpu-watch/snap-%04u.ppm",
		    n);
		f = fopen(path, "w");
		snprintf(path, sizeof(path),
		    "/var/tmp/pvgpu-watch/snap-%04u-a.pgm", n);
		fa = fopen(path, "w");
		if (f == NULL || fa == NULL) {
			if (f != NULL)
				fclose(f);
			if (fa != NULL)
				fclose(fa);
			return;
		}
		fprintf(f, "P6\n%llu %llu\n255\n", w, h);
		fprintf(fa, "P5\n%llu %llu\n255\n", w, h);
		for (uint64_t i = 0; i < w * h; i++) {
			uint8_t px[4];

			for (unsigned c = 0; c < 4; c++) {
				float v;

				if (!half) {
					px[c] = src[4 * i + c];
					continue;
				}
				v = ((const __fp16 *)src)[4 * i + c];
				px[c] = v <= 0 ? 0 : v >= 1 ? 255 :
				    (uint8_t)(v * 255 + 0.5f);
			}
			const uint8_t rgb[3] = { px[bgra ? 2 : 0], px[1],
			    px[bgra ? 0 : 2] };

			fwrite(rgb, 1, 3, f);
			fwrite(px + 3, 1, 1, fa);
			opaque += px[3] != 0;
		}
		fclose(f);
		fclose(fa);
		printf("darwin-display-host: watch: snap %04u tex %#x %llux%llu fmt %lu, "
		    "%u draws%s, %llu of %llu not transparent (command buffer "
		    "%#lx): %s\n", n, sref,
		    w, h, (unsigned long)x.pixelFormat, ndrawn,
		    limited ? " (limited)" : "", opaque, w * h,
		    (unsigned long)cbid,
		    names.UTF8String);
		fflush(stdout);
	}];
}

/*
 * the replay (rr_*, above): its own pass, then snapshotted; variant 0 the
 * draw alone, 1 with the pass's depth-stencil state and stencil
 * reference, 2 also with its viewport and scissor
 */
static void watch_replay_one(unsigned);

static void
watch_replay(void)
{
	/* 3 (the first draw left out): onto the pass's own colour 0, loaded;
	 * 4: in a pass with the real pass's own descriptor */
	for (unsigned v = 0; v < (rr_skipped ? 5 : 3); v++)
		watch_replay_one(v);
	rr_rp = nil;
	rr_ps = nil;
	rr_vb = rr_fb = rr_ib = nil;
	rr_tex = nil;
	rr_smp = nil;
	rr_ds = nil;
	rr_w = 0;
}

static void
watch_replay_one(unsigned variant)
{
	MTLTextureDescriptor *td = [MTLTextureDescriptor
	    texture2DDescriptorWithPixelFormat:rr_fmt width:rr_w height:rr_h
	    mipmapped:NO];
	MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor
	    renderPassDescriptor];
	id<MTLTexture> c0, c1;
	id<MTLRenderCommandEncoder> e;

	td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
	td.storageMode = MTLStorageModePrivate;
	c0 = [device newTextureWithDescriptor:td];
	td.pixelFormat = MTLPixelFormatRG16Float;
	c1 = [device newTextureWithDescriptor:td];
	if (variant == 3 && rcolor0 != nil)
		c0 = rcolor0;
	rp.colorAttachments[0].texture = c0;
	rp.colorAttachments[0].loadAction = variant == 3 ? MTLLoadActionLoad :
	    MTLLoadActionClear;
	rp.colorAttachments[0].clearColor = MTLClearColorMake(1, 1, 1, 1);
	rp.colorAttachments[0].storeAction = MTLStoreActionStore;
	rp.colorAttachments[1].texture = c1;
	rp.colorAttachments[1].loadAction = MTLLoadActionClear;
	rp.colorAttachments[1].storeAction = MTLStoreActionDontCare;
	/* depth, stencil as the pass had them (fresh, cleared; no test) */
	if (rr_dfmt != MTLPixelFormatInvalid) {
		td.pixelFormat = rr_dfmt;
		td.usage = MTLTextureUsageRenderTarget;
		rp.depthAttachment.texture = [device newTextureWithDescriptor:td];
		rp.depthAttachment.loadAction = MTLLoadActionClear;
		rp.depthAttachment.storeAction = MTLStoreActionDontCare;
	}
	if (rr_sfmt != MTLPixelFormatInvalid) {
		if (rr_sfmt != rr_dfmt) {
			td.pixelFormat = rr_sfmt;
			td.usage = MTLTextureUsageRenderTarget;
			rp.stencilAttachment.texture =
			    [device newTextureWithDescriptor:td];
		} else
			rp.stencilAttachment.texture = rp.depthAttachment.texture;
		rp.stencilAttachment.loadAction = MTLLoadActionClear;
		rp.stencilAttachment.storeAction = MTLStoreActionDontCare;
	}
	if (variant == 4) {
		if (rr_rp == nil)
			return;
		rp = [rr_rp copy];
		rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
		c0 = rp.colorAttachments[0].texture;
		c1 = c0;	/* (only checked for nil below) */
	}
	printf("darwin-display-host: watch: replay: depth fmt %lu, stencil fmt %lu\n",
	    (unsigned long)rr_dfmt, (unsigned long)rr_sfmt);
	if (c0 != nil && c1 != nil &&
	    (e = [rcb renderCommandEncoderWithDescriptor:rp]) != nil) {
		[e setRenderPipelineState:rr_ps];
		[e setVertexBuffer:rr_vb offset:rr_voff atIndex:0];
		[e setFragmentBuffer:rr_fb offset:rr_foff atIndex:0];
		[e setFragmentTexture:rr_tex atIndex:0];
		[e setFragmentSamplerState:rr_smp atIndex:0];
		if (variant >= 1) {
			[e setDepthStencilState:rr_ds];
			[e setStencilFrontReferenceValue:rr_sref[0]
			    backReferenceValue:rr_sref[1]];
		}
		if (variant >= 2 && rr_have_viewport)
			[e setViewport:rr_viewport];
		if (variant >= 2 && rr_have_scissor)
			[e setScissorRect:rr_scissor];
		[e drawIndexedPrimitives:rr_type indexCount:rr_count
		    indexType:rr_itype indexBuffer:rr_ib indexBufferOffset:rr_ioff];
		[e endEncoding];
		printf("darwin-display-host: watch: replay %u of the pass's last draw: "
		    "texture %s, sampler %s, buffers %s, depth-stencil %s, "
		    "viewport %s (%g %g %g %g %g %g), scissor %s (%lu %lu %lu "
		    "%lu); the next snap\n", variant,
		    rr_tex != nil ? "yes" : "NONE", rr_smp != nil ? "yes" : "NONE",
		    rr_vb != nil && rr_fb != nil ? "yes" : "NONE",
		    variant >= 1 && rr_ds != nil ? "yes" : "no",
		    variant >= 2 && rr_have_viewport ? "yes" : "no",
		    rr_viewport.originX, rr_viewport.originY, rr_viewport.width,
		    rr_viewport.height, rr_viewport.znear, rr_viewport.zfar,
		    variant >= 2 && rr_have_scissor ? "yes" : "no",
		    (unsigned long)rr_scissor.x, (unsigned long)rr_scissor.y,
		    (unsigned long)rr_scissor.width,
		    (unsigned long)rr_scissor.height);
		rsnap = c0;
		rsnapnames = [NSMutableString stringWithFormat:@"replay %u",
		    variant];
		watch_snap(rcb);
	}
}

static void
end_encoder(void)
{

	if (renc != nil) {
		[renc endEncoding];
		if (rsnap != nil)
			watch_snap(rcb);
		if (rr_ps != nil && rr_w != 0)
			watch_replay();
	}
	renc = nil;
	rsnap = nil;
	rcolor0 = nil;
	rlimited = false;
	if (trace_pass)
		trace = trace_pass = false;
	rpipeline = false;
	if (cenc != nil)
		[cenc endEncoding];
	cenc = nil;
	cpipeline = nil;
}

/*
 * The texture a pass attaches for t: its own, or for a memoryless one its
 * pool's -- the first for the pass's first of that description, the second
 * for another one, and so on (seen: the pass's memoryless textures so far).
 */
static id<MTLTexture>
pass_texture(PVTexture *t, NSMutableArray *seen)
{
	PVPool *pool = t.pool;
	NSUInteger n = 0;

	if (pool == nil)
		return (t.texture);
	for (PVTexture *o in seen) {
		if (o == t)
			break;
		if (o.pool == pool)
			n++;
	}
	if (![seen containsObject:t])
		[seen addObject:t];
	while (pool.backing.count <= n) {
		id<MTLTexture> tex = [device newTextureWithDescriptor:pool.desc];

		if (tex == nil) {
			ntexfail++;
			return (nil);
		}
		[pool.backing addObject:tex];
		if (++npooled > npooled_most)
			npooled_most = npooled;
	}
	return (pool.backing[n]);
}

static void late_texture(uint32_t gid, uint32_t ref);

/* a render pass's texture; one not made yet is looked for */
static PVTexture *
attachment(uint32_t ref)
{
	PVTexture *t = use_texture(ref);

	if (t == nil) {
		late_texture(rgid, ref);
		t = use_texture(ref);
	}
	return (t);
}

/* 0x1a: the render pass, its encoder begun */
static void
render_pass(const uint8_t *p, uint32_t len)
{
	NSMutableArray *seen = [NSMutableArray array];
	MTLRenderPassDescriptor *rp;
	PVTexture *t;
	unsigned i;

	end_encoder();
	rpass_draws = 0;
	tm_passes++;
	if (len < 0x248)
		return;
	rp = [MTLRenderPassDescriptor renderPassDescriptor];
	for (i = 0; i < 8; i++) {
		const uint8_t *a = p + 0x4c + i * 0x3c;
		MTLRenderPassColorAttachmentDescriptor *c;

		if (*(const uint32_t *)a == 0)
			continue;
		if ((t = attachment(*(const uint32_t *)a)) == nil) {
			printf("darwin-display-host: render pass: no texture %#x\n",
			    *(const uint32_t *)a);
			continue;
		}
		c = rp.colorAttachments[i];
		c.texture = pass_texture(t, seen);
		if (strstr(watch_draws, "copies") != NULL &&
		    (t.copied || t.parent != nil) &&
		    c.texture.mipmapLevelCount > 1)
			printf("darwin-display-host: copies: guest %u pass into %#x%s "
			    "(%lux%lu, %lu levels), level %u, store %u\n", rgid,
			    *(const uint32_t *)a, t.parent != nil ? " (view)" : "",
			    (unsigned long)c.texture.width,
			    (unsigned long)c.texture.height,
			    (unsigned long)c.texture.mipmapLevelCount,
			    *(const uint16_t *)(a + 8), *(const uint16_t *)(a + 0x16));
		if (*(const uint16_t *)(a + 0x16) == MTLStoreActionStore &&
		    t.pool == nil)
			texture_written(t, *(const uint16_t *)(a + 8), 1);
		c.level = *(const uint16_t *)(a + 8);
		c.slice = *(const uint16_t *)(a + 10);
		c.depthPlane = *(const uint16_t *)(a + 12);
		c.loadAction = *(const uint16_t *)(a + 0x14);
		c.storeAction = *(const uint16_t *)(a + 0x16);
		c.clearColor = MTLClearColorMake(*(const double *)(a + 0x1c),
		    *(const double *)(a + 0x24), *(const double *)(a + 0x2c),
		    *(const double *)(a + 0x34));
		if (trace)
			printf("darwin-display-host:   color %u: texture %#x (surface %u, "
			    "%lux%lu, format %lu), load %u, store %u, clear "
			    "(%g %g %g %g)\n", i, *(const uint32_t *)a,
			    t.surface, (unsigned long)c.texture.width,
			    (unsigned long)c.texture.height,
			    (unsigned long)c.texture.pixelFormat,
			    *(const uint16_t *)(a + 0x14),
			    *(const uint16_t *)(a + 0x16), c.clearColor.red,
			    c.clearColor.green, c.clearColor.blue,
			    c.clearColor.alpha);
		if (*(const uint32_t *)(a + 4) != 0 &&
		    (t = attachment(*(const uint32_t *)(a + 4))) != nil) {
			c.resolveTexture = t.texture;
			c.resolveLevel = *(const uint16_t *)(a + 0xe);
			c.resolveSlice = *(const uint16_t *)(a + 0x10);
			texture_written(t, *(const uint16_t *)(a + 0xe), 1);
		}
	}
	if (*(const uint32_t *)p != 0 &&
	    (t = attachment(*(const uint32_t *)p)) != nil) {
		rp.depthAttachment.texture = pass_texture(t, seen);
		rp.depthAttachment.loadAction = *(const uint16_t *)(p + 0x14);
		rp.depthAttachment.storeAction = *(const uint16_t *)(p + 0x16);
		rp.depthAttachment.clearDepth = *(const double *)(p + 0x1c);
	}
	if (*(const uint32_t *)(p + 0x28) != 0 &&
	    (t = attachment(*(const uint32_t *)(p + 0x28))) != nil) {
		rp.stencilAttachment.texture = pass_texture(t, seen);
		rp.stencilAttachment.loadAction = *(const uint16_t *)(p + 0x3c);
		rp.stencilAttachment.storeAction = *(const uint16_t *)(p + 0x3e);
		rp.stencilAttachment.clearStencil =
		    *(const uint32_t *)(p + 0x44);
	}
	if ((*(const uint32_t *)p != 0 && rp.depthAttachment.texture == nil) ||
	    (*(const uint32_t *)(p + 0x28) != 0 &&
	    rp.stencilAttachment.texture == nil))
		printf("darwin-display-host: render pass: no depth texture %#x or "
		    "stencil texture %#x\n", *(const uint32_t *)p,
		    *(const uint32_t *)(p + 0x28));
	if (trace && (rp.depthAttachment.texture != nil ||
	    rp.stencilAttachment.texture != nil))
		printf("darwin-display-host:   depth: texture %#x (format %lu), load %lu, "
		    "store %lu; stencil: texture %#x (format %lu, %lux%lu), "
		    "load %lu, store %lu, clear %u\n", *(const uint32_t *)p,
		    (unsigned long)rp.depthAttachment.texture.pixelFormat,
		    (unsigned long)rp.depthAttachment.loadAction,
		    (unsigned long)rp.depthAttachment.storeAction,
		    *(const uint32_t *)(p + 0x28),
		    (unsigned long)rp.stencilAttachment.texture.pixelFormat,
		    (unsigned long)rp.stencilAttachment.texture.width,
		    (unsigned long)rp.stencilAttachment.texture.height,
		    (unsigned long)rp.stencilAttachment.loadAction,
		    (unsigned long)rp.stencilAttachment.storeAction,
		    rp.stencilAttachment.clearStencil);
	if (*(const uint64_t *)(p + 0x238) != 0) {
		rp.renderTargetWidth = *(const uint64_t *)(p + 0x238);
		rp.renderTargetHeight = *(const uint64_t *)(p + 0x240);
	}
	/* the watch's: the pass's colour attachments */
	if (watch_draws[0] != '\0') {
		NSMutableString *a = [NSMutableString string];

		for (unsigned i = 0; i < 4; i++) {
			MTLRenderPassColorAttachmentDescriptor *c =
			    rp.colorAttachments[i];

			if (c.texture != nil)
				[a appendFormat:@" color%u %lux%lu fmt %lu level %lu "
				    "load %lu store %lu%s;", i,
				    (unsigned long)c.texture.width,
				    (unsigned long)c.texture.height,
				    (unsigned long)c.texture.pixelFormat,
				    (unsigned long)c.level,
				    (unsigned long)c.loadAction,
				    (unsigned long)c.storeAction,
				    c.texture.storageMode ==
				    MTLStorageModeMemoryless ? " memoryless" : ""];
		}
		if (rp.depthAttachment.texture != nil)
			[a appendFormat:@" depth fmt %lu load %lu store %lu;",
			    (unsigned long)rp.depthAttachment.texture.pixelFormat,
			    (unsigned long)rp.depthAttachment.loadAction,
			    (unsigned long)rp.depthAttachment.storeAction];
		if (rp.stencilAttachment.texture != nil)
			[a appendFormat:@" stencil fmt %lu %lux%lu load %lu store "
			    "%lu clear %u;",
			    (unsigned long)rp.stencilAttachment.texture.pixelFormat,
			    (unsigned long)rp.stencilAttachment.texture.width,
			    (unsigned long)rp.stencilAttachment.texture.height,
			    (unsigned long)rp.stencilAttachment.loadAction,
			    (unsigned long)rp.stencilAttachment.storeAction,
			    rp.stencilAttachment.clearStencil];
		rpattach = a;
	}
	rcolor0 = rp.colorAttachments[0].texture;
	rcolor0_ref = *(const uint32_t *)(p + 0x4c);
	rdfmt = rp.depthAttachment.texture.pixelFormat;
	rsfmt = rp.stencilAttachment.texture.pixelFormat;
	rhave_viewport = rhave_scissor = false;
	rsref[0] = rsref[1] = 0;
	rlimited = rcolor0 != nil && first_limits();
	/* a limited pass with K (one pass) is traced too */
	if (rlimited && first_k != 0 && !trace) {
		trace = true;
		trace_pass = true;
	}
	if (rlimited) {
		rr_rp = [rp copy];
		printf("darwin-display-host: watch: limited pass: render target %lux%lu, "
		    "raster samples %lu, tile %lux%lu, imageblock %lu, "
		    "threadgroup memory %lu, visibility buffer %s, layers %lu\n",
		    (unsigned long)rp.renderTargetWidth,
		    (unsigned long)rp.renderTargetHeight,
		    (unsigned long)rp.defaultRasterSampleCount,
		    (unsigned long)rp.tileWidth, (unsigned long)rp.tileHeight,
		    (unsigned long)rp.imageblockSampleLength,
		    (unsigned long)rp.threadgroupMemoryLength,
		    rp.visibilityResultBuffer != nil ? "yes" : "no",
		    (unsigned long)rp.renderTargetArrayLength);
	}
	/* "split": the GPU has finished all before this pass when it starts */
	if (rlimited && split_pass) {
		const uint64_t t = now_ns();

		[rcb commit];
		[rcb waitUntilCompleted];
		printf("darwin-display-host: watch: split: the work before the pass done "
		    "in %.3f ms (%s)\n", (now_ns() - t) / 1e6,
		    rcb.error != nil ? rcb.error.localizedDescription.UTF8String :
		    "no error");
		rcb = [queue commandBuffer];
	}
	/*
	 * A submission of many passes goes to the GPU in parts, so that it
	 * draws the first ones while the rest are encoded.  A frame of
	 * WindowServer's with a glass toolbar over what scrolls is 34 passes,
	 * and only just missed every second refresh.
	 */
	if (tm_passes > rcb_first_pass + PART_PASSES) {
		[rcb addCompletedHandler:^(id<MTLCommandBuffer> cb) {
			if (cb.error != nil) {
				printf("darwin-display-host: command buffer "
				    "failed: %s\n",
				    cb.error.localizedDescription.UTF8String);
				__sync_fetch_and_add(&nreplayfail, 1);
			}
		}];
		[rcb commit];
		rcb = [queue commandBuffer];
		rcb_first_pass = tm_passes - 1;
	}
	renc = [rcb renderCommandEncoderWithDescriptor:rp];
	if (renc == nil)
		printf("darwin-display-host: render pass: no encoder\n");
}

/* {u32 first, u32 count, then count refs}: textures or samplers */
static void
bind_refs(uint32_t op, const uint8_t *p, uint32_t len)
{
	uint32_t first, count, i, ref;

	if (len < 8)
		return;
	first = *(const uint32_t *)p;
	count = *(const uint32_t *)(p + 4);
	for (i = 0; i < count && 8 + 4 * (i + 1) <= len; i++) {
		ref = *(const uint32_t *)(p + 8 + 4 * i);
		if (op == PG_FRAG_TEXTURES && first + i < 16)
			rftex[first + i] = ref;
		if (op == PG_FRAG_SAMPLERS && first + i < 4)
			rfsamp[first + i] = ref;
		switch (op) {
		case PG_FRAG_TEXTURES:
			[renc setFragmentTexture:use_texture(ref).texture
			    atIndex:first + i];
			break;
		case PG_VERT_TEXTURES:
			[renc setVertexTexture:use_texture(ref).texture
			    atIndex:first + i];
			break;
		case PG_FRAG_SAMPLERS:
			[renc setFragmentSamplerState:lookup(samplers, rgid, ref)
			    atIndex:first + i];
			break;
		case PG_VERT_SAMPLERS:
			[renc setVertexSamplerState:lookup(samplers, rgid, ref)
			    atIndex:first + i];
			break;
		}
	}
}

/*
 * {u32 first, u32 count, then {u32 ref, float smallest level, float largest}
 * each} (read from the driver's code): WebGL's samplers.
 */
static void
bind_samplers_lod(bool vertex, const uint8_t *p, uint32_t len)
{
	uint32_t first, count, i;

	if (len < 8)
		return;
	first = *(const uint32_t *)p;
	count = *(const uint32_t *)(p + 4);
	for (i = 0; i < count && 8 + 12 * (i + 1) <= len; i++) {
		const uint8_t *e = p + 8 + 12 * i;
		const uint32_t ref = *(const uint32_t *)e;
		const float lo = *(const float *)(e + 4);
		const float hi = *(const float *)(e + 8);
		id<MTLSamplerState> s = lookup(samplers, rgid, ref);

		if (!vertex && first + i < 4)
			rfsamp[first + i] = ref;
		if (s == nil && vertex)
			[renc setVertexSamplerState:nil atIndex:first + i];
		else if (s == nil)
			[renc setFragmentSamplerState:nil atIndex:first + i];
		else if (vertex)
			[renc setVertexSamplerState:s lodMinClamp:lo
			    lodMaxClamp:hi atIndex:first + i];
		else
			[renc setFragmentSamplerState:s lodMinClamp:lo
			    lodMaxClamp:hi atIndex:first + i];
	}
}

/* {u32 first, u32 count, then {u32 ref, u64 offset} each} */
static void
bind_buffers(bool vertex, const uint8_t *p, uint32_t len)
{
	uint32_t first, count, i;

	if (len < 8)
		return;
	first = *(const uint32_t *)p;
	count = *(const uint32_t *)(p + 4);
	for (i = 0; i < count && 8 + 12 * (i + 1) <= len; i++) {
		const uint8_t *e = p + 8 + 12 * i;
		id<MTLBuffer> b = use_buffer(*(const uint32_t *)e);
		uint64_t off = *(const uint64_t *)(e + 4);

		if (vertex && first + i == 1) {
			rvb1 = *(const uint32_t *)e;
			rvb1_off = off;
		}
		if (!vertex && first + i == 0) {
			rfb0 = *(const uint32_t *)e;
			rfb0_off = off;
		}
		if (vertex && first + i == 0) {
			rvb0 = *(const uint32_t *)e;
			rvb0_off = off;
		}
		if (vertex)
			[renc setVertexBuffer:b offset:off atIndex:first + i];
		else
			[renc setFragmentBuffer:b offset:off atIndex:first + i];
		/* PVGPU_TRACE: the start of what a draw is given there (a
		 * fill's color, a layer's matrix), as the GPU will read it */
		if (trace) {
			PVBuffer *pb = lookup(buffers, rgid,
			    *(const uint32_t *)e);

			if (pb != nil && off < pb.length)
				hexdump(vertex ? "vertex buffer" :
				    "fragment buffer", first + i,
				    pb.bytes + off, (uint32_t)MIN(
				    pb.length - off, vertex ? 64 : 256));
		}
	}
}

/*
 * The replay's draw (rr_*): the last draw a limited pass makes, or
 * (SKIPPED) the first it leaves out, with the state as now
 */
static void
rr_capture(uint32_t type, uint32_t itype, uint32_t ref, uint64_t count,
    uint64_t off, bool skipped)
{
	PVTexture *t = rftex[0] != 0 ? lookup(textures, rgid, rftex[0]) : nil;

	rr_ps = lookup(pipelines, rgid, rpref);
	rr_vb = ((PVBuffer *)lookup(buffers, rgid, rvb0)).buffer;
	rr_fb = ((PVBuffer *)lookup(buffers, rgid, rfb0)).buffer;
	rr_voff = rvb0_off;
	rr_foff = rfb0_off;
	rr_ib = use_buffer(ref);
	rr_ioff = off;
	rr_count = count;
	rr_type = type;
	rr_itype = itype;
	rr_tex = t.texture;
	rr_smp = rfsamp[0] != 0 ? lookup(samplers, rgid, rfsamp[0]) : nil;
	rr_w = rcolor0.width;
	rr_h = rcolor0.height;
	rr_fmt = rcolor0.pixelFormat;
	rr_dfmt = rdfmt;
	rr_sfmt = rsfmt;
	rr_ds = rdsref != 0 ? lookup(dsstates, rgid, rdsref) : nil;
	rr_viewport = rviewport;
	rr_scissor = rscissor;
	rr_have_viewport = rhave_viewport;
	rr_have_scissor = rhave_scissor;
	rr_sref[0] = rsref[0];
	rr_sref[1] = rsref[1];
	rr_skipped = skipped;
	printf("darwin-display-host: watch: replay will be of %s (pipeline %#x)\n",
	    skipped ? "the first draw left out" : "the last draw", rpref);
}

/* a traced pass: a small mesh's vertices, their first 12 floats */
static void
trace_vertices(uint64_t start, uint64_t count)
{
	PVBuffer *vb = lookup(buffers, rgid, rvb1);
	const uint64_t n = MIN(rstride, 48);
	float v[12];

	if (!trace_pass || vb == nil || rstride < 16)
		return;
	for (uint64_t i = start; i < start + MIN(count, 256); i++) {
		if (rvb1_off + i * rstride + n > vb.length)
			break;
		memcpy(v, (const uint8_t *)vb.bytes + rvb1_off + i * rstride, n);
		printf("  v%llu:", (unsigned long long)i);
		for (unsigned k = 0; k < n / 4; k++)
			printf(" %.9g", v[k]);
		printf("\n");
	}
}

/* and a draw without indices */
static void
trace_plain(uint64_t type, uint64_t start, uint64_t count)
{

	if (!trace_pass)
		return;
	printf("darwin-display-host: watch: %s: type %llu, vertices %llu + %llu\n",
	    rpname.UTF8String, (unsigned long long)type,
	    (unsigned long long)start, (unsigned long long)count);
	trace_vertices(start, count);
}

static void
draw_indexed(uint32_t type, uint32_t itype, uint32_t ref, uint64_t count,
    uint64_t off, uint64_t instances)
{
	id<MTLBuffer> b = use_buffer(ref);

	if (b == nil)
		return;
	/*
	 * PVGPU_TRACE: where the draw's vertices are (CoreAnimation's: float4
	 * positions first in vertex buffer 1, pixels), and the attributes
	 * that follow the first one's position.
	 */
	if (trace && itype == MTLIndexTypeUInt16) {
		PVBuffer *ib = lookup(buffers, rgid, ref);
		PVBuffer *vb = lookup(buffers, rgid, rvb1);
		float lo[2] = { 1e30f, 1e30f }, hi[2] = { -1e30f, -1e30f }, v[12];
		uint64_t i, n = 0;
		uint16_t ix;

		for (i = 0; ib != nil && vb != nil && rstride >= 16 &&
		    i < count && off + 2 * (i + 1) <= ib.length; i++) {
			memcpy(&ix, ib.bytes + off + 2 * i, 2);
			if (rvb1_off + (uint64_t)ix * rstride + 16 > vb.length)
				continue;
			memcpy(v, vb.bytes + rvb1_off + (uint64_t)ix * rstride, 16);
			lo[0] = MIN(lo[0], v[0]), hi[0] = MAX(hi[0], v[0]);
			lo[1] = MIN(lo[1], v[1]), hi[1] = MAX(hi[1], v[1]);
			n++;
		}
		if (n != 0) {
			printf("darwin-display-host:   draw: %llu indices, x %g..%g, y "
			    "%g..%g; vertex 0:", (unsigned long long)count,
			    lo[0], hi[0], lo[1], hi[1]);
			if (rvb1_off + MIN(rstride, 48) <= vb.length) {
				memcpy(v, vb.bytes + rvb1_off, MIN(rstride, 48));
				for (i = 0; i < MIN(rstride, 48) / 4; i++)
					printf(" %g", v[i]);
			}
			printf("\n");
		}
	}
	/* a traced pass: the indices, as the vertex functions get them */
	if (trace_pass) {
		PVBuffer *ib = lookup(buffers, rgid, ref);
		const unsigned isz = itype == MTLIndexTypeUInt16 ? 2 : 4;
		uint32_t top = 0;

		printf("darwin-display-host: watch: %s: indices (%u bytes) at %#llx:",
		    rpname.UTF8String, isz, (unsigned long long)off);
		for (uint64_t i = 0; ib != nil && i < MIN(count, 512) &&
		    off + isz * (i + 1) <= ib.length; i++) {
			uint32_t ix = 0;

			memcpy(&ix, (const uint8_t *)ib.bytes + off + isz * i, isz);
			printf(" %u", ix);
			top = MAX(top, ix);
		}
		printf("\n");
		trace_vertices(0, (uint64_t)top + 1);
		if (rlimited && rpass_draws == first_draws && instances == 1) {
			rr_capture(type, itype, ref, count, off, false);
			/* "rebind": what the replay sets, set again here */
			if (rebind_last) {
				/* nil first: Darling's encoder drops a bind of
				 * what its slot already holds */
				if (strchr(rebind_slots, 'v') != NULL)
					[renc setVertexBuffer:nil offset:0
					    atIndex:0];
				if (strchr(rebind_slots, 'f') != NULL)
					[renc setFragmentBuffer:nil offset:0
					    atIndex:0];
				if (strchr(rebind_slots, 't') != NULL)
					[renc setFragmentTexture:nil atIndex:0];
				if (strchr(rebind_slots, 's') != NULL)
					[renc setFragmentSamplerState:nil
					    atIndex:0];
				[renc setRenderPipelineState:rr_ps];
				[renc setVertexBuffer:rr_vb offset:rr_voff
				    atIndex:0];
				[renc setFragmentBuffer:rr_fb offset:rr_foff
				    atIndex:0];
				[renc setFragmentTexture:rr_tex atIndex:0];
				[renc setFragmentSamplerState:rr_smp atIndex:0];
				if (rr_ds != nil)
					[renc setDepthStencilState:rr_ds];
				[renc setStencilFrontReferenceValue:rr_sref[0]
				    backReferenceValue:rr_sref[1]];
				if (rr_have_viewport)
					[renc setViewport:rr_viewport];
				if (rr_have_scissor)
					[renc setScissorRect:rr_scissor];
				printf("darwin-display-host: watch: rebind: the replay's "
				    "state set again before the last draw\n");
			}
		}
	}
	watch_call("indexed", type, off, count, instances);
	if (instances == 1)
		[renc drawIndexedPrimitives:type indexCount:count
		    indexType:itype indexBuffer:b indexBufferOffset:off];
	else
		[renc drawIndexedPrimitives:type indexCount:count
		    indexType:itype indexBuffer:b indexBufferOffset:off
		    instanceCount:instances];
	ndraws++;
}

/*
 * A compute command (0xc8-0xe6).  The stream opens no compute encoder
 * explicitly: the first compute op after a render pass (or at the start)
 * begins one, and a render pass ends it.  Bindings have the render ops'
 * shapes: 0xcb buffers {u32 first, n, {u32 ref, u64 off}}, 0xcf a buffer
 * offset {u32 index, u64 off}, 0xce textures and 0xcc samplers {u32
 * first, n, u32 refs}; 0xd0 the pipeline {u32 ref}; 0xc8/0xca dispatch
 * {u64 groups or threads w, h, d; u64 threads per group w, h, d}; 0xc9 an
 * indirect dispatch {u64 threads per group w, h, d; u64 offset; u32 buffer
 * ref}.
 */
static PVTexture *csource;	/* the compute encoder's texture 0 */

static void
replay_compute(uint32_t op, const uint8_t *p, uint32_t len)
{
	uint32_t first, count, i;

	if (cenc == nil) {
		end_encoder();
		cenc = [rcb computeCommandEncoder];
		if (cenc == nil)
			return;
	}
	switch (op) {
	case 0xd0:
		cpipeline = len >= 4 ?
		    lookup(cpipelines, rgid, *(const uint32_t *)p) : nil;
		if (cpipeline != nil)
			[cenc setComputePipelineState:cpipeline];
		else if (trace)
			printf("darwin-display-host:   (no compute pipeline)\n");
		break;
	case 0xcb:
		if (len < 8)
			break;
		first = *(const uint32_t *)p;
		count = *(const uint32_t *)(p + 4);
		for (i = 0; i < count && 8 + 12 * (i + 1) <= len; i++) {
			const uint8_t *e = p + 8 + 12 * i;

			[cenc setBuffer:use_buffer(*(const uint32_t *)e)
			    offset:*(const uint64_t *)(e + 4) atIndex:first + i];
			/* PVGPU_TRACE: what a small one holds (a kernel's
			 * parameters), as the GPU will read it */
			if (trace) {
				PVBuffer *b = lookup(buffers, rgid,
				    *(const uint32_t *)e);
				uint64_t off = *(const uint64_t *)(e + 4);

				if (b != nil && b.length <= 4096 &&
				    off < b.length)
					hexdump("compute buffer", first + i,
					    b.bytes + off, (uint32_t)MIN(
					    b.length - off, 96));
			}
		}
		break;
	case 0xcf:
		if (len >= 12)
			[cenc setBufferOffset:*(const uint64_t *)(p + 4)
			    atIndex:*(const uint32_t *)p];
		break;
	/* setThreadgroupMemoryLength:atIndex:, {u64 length, u32 index} (not
	 * 0xcf's order) */
	case 0xd3:
		if (len >= 12)
			[cenc setThreadgroupMemoryLength:*(const uint64_t *)p
			    atIndex:*(const uint32_t *)(p + 8)];
		break;
	case 0xce:
	case 0xcc:
		if (len < 8)
			break;
		first = *(const uint32_t *)p;
		count = *(const uint32_t *)(p + 4);
		for (i = 0; i < count && 8 + 4 * (i + 1) <= len; i++) {
			uint32_t ref = *(const uint32_t *)(p + 8 + 4 * i);

			if (op == 0xcc) {
				[cenc setSamplerState:lookup(samplers, rgid, ref)
				    atIndex:first + i];
				continue;
			}
			PVTexture *t = use_texture(ref);

			if (first + i == 0)
				csource = t;
			[cenc setTexture:t.texture atIndex:first + i];
			/* a kernel may write it: a copy comes back */
			if (t != nil && (t.texture.usage == 0 ||
			    (t.texture.usage & MTLTextureUsageShaderWrite) != 0))
				texture_written(t, 0,
				    (unsigned)t.texture.mipmapLevelCount);
		}
		break;
	case 0xc8:
	case 0xca: {
		const uint64_t *w = (const uint64_t *)p;

		if (len < 48 || cpipeline == nil)
			break;
		if (w[0] == 0 || w[1] == 0 || w[2] == 0 || w[3] == 0 ||
		    w[4] == 0 || w[5] == 0) {
			printf("darwin-display-host: dispatch %#x: an empty size (%llu %llu "
			    "%llu, %llu %llu %llu): skipped\n", op,
			    (unsigned long long)w[0], (unsigned long long)w[1],
			    (unsigned long long)w[2], (unsigned long long)w[3],
			    (unsigned long long)w[4], (unsigned long long)w[5]);
			break;
		}
		/*
		 * PVGPU_DUMP: what a kernel's first texture, an 8-bit plane
		 * on a surface, holds in the guest's memory as its dispatch
		 * is encoded (dispatch-N.pgm, an eighth of its size): which
		 * of a client's CPU writes the GPU work is given.
		 */
		if (dumpdir != NULL && csource != nil && csource.surface != 0 &&
		    csource.bytes != NULL && csource.texture.pixelFormat ==
		    MTLPixelFormatR8Unorm) {
			static unsigned nth;
			char path[512];
			FILE *f;
			uint64_t x, y, tw = csource.texture.width,
			    th = csource.texture.height;

			snprintf(path, sizeof(path), "%s/dispatch-%04u.pgm",
			    dumpdir, nth++);
			if ((f = fopen(path, "w")) != NULL) {
				fprintf(f, "P5\n%llu %llu\n255\n", tw / 8,
				    th / 8);
				for (y = 0; y + 8 <= th; y += 8)
					for (x = 0; x + 8 <= tw; x += 8)
						fputc(csource.bytes[y *
						    csource.bytesPerRow + x],
						    f);
				fclose(f);
			}
		}
		if (op == 0xc8)
			[cenc dispatchThreadgroups:MTLSizeMake(w[0], w[1], w[2])
			    threadsPerThreadgroup:MTLSizeMake(w[3], w[4], w[5])];
		else
			[cenc dispatchThreads:MTLSizeMake(w[0], w[1], w[2])
			    threadsPerThreadgroup:MTLSizeMake(w[3], w[4], w[5])];
		ndispatches++;
		break;
	}
	case 0xc9: {
		const uint64_t *w = (const uint64_t *)p;
		id<MTLBuffer> b;

		if (len < 36 || cpipeline == nil)
			break;
		b = use_buffer(*(const uint32_t *)(p + 32));
		if (b == nil || w[0] == 0 || w[1] == 0 || w[2] == 0 ||
		    (w[3] & 3) != 0 || b.length < 12 ||
		    w[3] > b.length - 12) {
			note_op(op, "(indirect dispatch) without its buffer, or "
			    "with a size or offset out of range: skipped");
			break;
		}
		[cenc dispatchThreadgroupsWithIndirectBuffer:b
		    indirectBufferOffset:w[3]
		    threadsPerThreadgroup:MTLSizeMake(w[0], w[1], w[2])];
		ndispatches++;
		break;
	}
	default:
		note_op(op, "(compute) not replayed yet");
		break;
	}
}

/*
 * 0x1c2, PGSerializerInfoCommandEncoder computePipelineStateInfo:info:
 * {u32 compute pipeline ref, u32 buffer ref, u64 offset}: the host writes
 * the pipeline's sizes at buffer + offset, 28 bytes {u64
 * maxTotalThreadsPerThreadgroup, u64 threadExecutionWidth, u64
 * staticThreadgroupMemoryLength, u32 0}; the guest's completion handler
 * copies them into the pipeline (-[AppleParavirtComputePipelineState
 * getComputePipelineStateInfo:] commits and waits).  Unanswered, they were
 * whatever the buffer held -- threadExecutionWidth 0 -- and VideoToolbox
 * sized every dispatch from them: (0,0,1) threadgroups of (0,0,1).
 */
static void
compute_pipeline_info(const uint8_t *p, uint32_t len)
{
	id<MTLComputePipelineState> ps;
	PVBuffer *b;
	uint64_t off, info[3];
	uint32_t zero = 0;

	if (len < 16)
		return;
	ps = lookup(cpipelines, rgid, *(const uint32_t *)p);
	b = lookup(buffers, rgid, *(const uint32_t *)(p + 4));
	off = *(const uint64_t *)(p + 8);
	if (ps == nil || b == nil || off + 28 > b.length) {
		printf("darwin-display-host: compute pipeline info: pipeline %#x %s, "
		    "buffer %#x %s (+%#llx)\n", *(const uint32_t *)p,
		    ps ? "known" : "unknown", *(const uint32_t *)(p + 4),
		    b ? "known" : "unknown", (unsigned long long)off);
		return;
	}
	info[0] = ps.maxTotalThreadsPerThreadgroup;
	info[1] = ps.threadExecutionWidth;
	info[2] = ps.staticThreadgroupMemoryLength;
	memcpy(b.bytes + off, info, sizeof(info));
	memcpy(b.bytes + off + 24, &zero, 4);
	if (b.copied)
		memcpy((uint8_t *)b.buffer.contents + off, b.bytes + off, 28);
	if (trace)
		printf("darwin-display-host:   compute pipeline %#x: %llu threads, width "
		    "%llu, %llu bytes threadgroup memory\n",
		    *(const uint32_t *)p, (unsigned long long)info[0],
		    (unsigned long long)info[1], (unsigned long long)info[2]);
}

/* One command; false when the stream can't be followed further. */
static bool
replay_op(uint32_t op, const uint8_t *p, uint32_t len)
{

	if (trace) {
		printf("darwin-display-host:   op %#x (%u):", op, len);
		for (uint32_t i = 0; i < len / 4 && i < 12; i++)
			printf(" %x", ((const uint32_t *)p)[i]);
		printf("%s\n", op >= 0xc8 && op <= 0xe6 ? "" :
		    renc == nil && op != PG_RENDER_PASS ?
		    " (no encoder)" : op == PG_PIPELINE && len >= 4 &&
		    lookup(pipelines, rgid, *(const uint32_t *)p) == nil ?
		    " (no pipeline)" : "");
	}
	if (op == PG_RENDER_PASS) {
		render_pass(p, len);
		return (true);
	}
	if (op >= 0x1e && op <= 0x24)		/* render pass extras */
		return (true);
	if (op >= 0xc8 && op <= 0xe6) {
		replay_compute(op, p, len);
		return (true);
	}
	if (op == 0x1c2) {			/* info: no encoder of its own */
		compute_pipeline_info(p, len);
		return (true);
	}
	/*
	 * 0x133, -[PGSerializerBlitCommandEncoder generateMipmapsForTexture:]
	 * {u32 texture ref}: a blit encoder of its own.  WindowServer makes
	 * the smaller levels of a layer's texture so (the Language Chooser's
	 * background, 3840 wide, 12 levels); skipped, the levels it then
	 * samples were empty.
	 */
	if (op == 0x133 && len >= 4) {
		PVTexture *t;
		id<MTLBlitCommandEncoder> be;

		end_encoder();
		t = use_texture(*(const uint32_t *)p);
		if (t != nil && t.texture.mipmapLevelCount > 1 &&
		    (be = [rcb blitCommandEncoder]) != nil) {
			[be generateMipmapsForTexture:t.texture];
			if (strstr(watch_draws, "copies") != NULL)
				printf("darwin-display-host: copies: guest %u mipmaps of "
				    "%#x%s%s\n", rgid, *(const uint32_t *)p,
				    t.copied ? " (copied)" : "",
				    t.parent != nil ? " (view)" : "");
			[be endEncoding];
			/* from level 0, which stays as it is */
			texture_written(t, 1,
			    (unsigned)t.texture.mipmapLevelCount - 1);
			nmipmaps++;
		} else if (trace)
			printf("darwin-display-host:   (no mipmaps made: texture %#x %s)\n",
			    *(const uint32_t *)p, t == nil ? "unknown" :
			    "has one level");
		return (true);
	}
	/*
	 * 0x12e, -[PGSerializerBlitCommandEncoder copyFromTexture:
	 * sourceSlice:sourceLevel:sourceOrigin:sourceSize:toBuffer:
	 * destinationOffset:destinationBytesPerRow:destinationBytesPerImage:
	 * options:], 88 bytes: {u32 texture ref, u32 buffer ref, u64 origin
	 * x, y, z, u64 size w, h, d, u64 offset, bytes per row, bytes per
	 * image, u16 slice, u16 level, u16 options} (read from the driver's
	 * code; the options aren't used).  The icon renderer reads its icon
	 * back so, and found it empty: every application's icon was the
	 * generic one and the Dock's were blank.
	 */
	if (op == 0x12e && len >= 88) {
		const uint64_t *q = (const uint64_t *)(p + 8);
		uint32_t slice = *(const uint16_t *)(p + 80);
		uint32_t level = *(const uint16_t *)(p + 82);
		id<MTLBlitCommandEncoder> be;
		id<MTLTexture> tx;
		id<MTLBuffer> b;
		PVTexture *t;
		uint64_t w, h, d, need;

		end_encoder();
		t = use_texture(*(const uint32_t *)p);
		b = use_buffer(*(const uint32_t *)(p + 4));
		tx = t.texture;
		if (tx == nil || b == nil) {
			note_op(op, "(texture to buffer) without its texture or "
			    "buffer: skipped");
			return (true);
		}
		w = MAX(tx.width >> level, 1);
		h = MAX(tx.height >> level, 1);
		d = tx.textureType == MTLTextureType3D ?
		    MAX(tx.depth >> level, 1) : 1;
		need = q[8] * (q[5] != 0 ? q[5] - 1 : 0) +
		    q[7] * (q[4] != 0 ? q[4] - 1 : 0) + q[7];
		if (level >= tx.mipmapLevelCount ||
		    slice >= MAX(tx.arrayLength, 1) *
		    (tx.textureType == MTLTextureTypeCube ? 6 : 1) ||
		    q[0] + q[3] > w || q[1] + q[4] > h || q[2] + q[5] > d ||
		    q[6] > b.length || need > b.length - q[6]) {
			note_op(op, "(texture to buffer) out of range: skipped");
			return (true);
		}
		if ((be = [rcb blitCommandEncoder]) != nil) {
			[be copyFromTexture:tx sourceSlice:slice sourceLevel:level
			    sourceOrigin:MTLOriginMake(q[0], q[1], q[2])
			    sourceSize:MTLSizeMake(q[3], q[4], q[5])
			    toBuffer:b destinationOffset:q[6]
			    destinationBytesPerRow:q[7]
			    destinationBytesPerImage:q[8]];
			[be endEncoding];
		}
		return (true);
	}
	/*
	 * 0x12c, -[PGSerializerBlitCommandEncoder copyFromBuffer:
	 * sourceOffset:sourceBytesPerRow:sourceBytesPerImage:sourceSize:
	 * toTexture:destinationSlice:destinationLevel:destinationOrigin:
	 * options:], 88 bytes: {u32 buffer ref, u32 texture ref, u64 offset,
	 * bytes per row, bytes per image, u64 size w, h, d, u64 origin x, y,
	 * z, u16 slice, u16 level, u32 options} (read from the driver's code;
	 * the options aren't used).  Skipped, a program's uploaded textures
	 * were empty.
	 */
	if (op == 0x12c && len >= 88) {
		const uint64_t *q = (const uint64_t *)(p + 8);
		uint32_t slice = *(const uint16_t *)(p + 80);
		uint32_t level = *(const uint16_t *)(p + 82);
		id<MTLBlitCommandEncoder> be;
		id<MTLTexture> tx;
		id<MTLBuffer> b;
		PVTexture *t;
		uint64_t w, h, d, need;

		end_encoder();
		b = use_buffer(*(const uint32_t *)p);
		t = use_texture(*(const uint32_t *)(p + 4));
		tx = t.texture;
		if (tx == nil || b == nil) {
			note_op(op, "(buffer to texture) without its texture or "
			    "buffer: skipped");
			return (true);
		}
		w = MAX(tx.width >> level, 1);
		h = MAX(tx.height >> level, 1);
		d = tx.textureType == MTLTextureType3D ?
		    MAX(tx.depth >> level, 1) : 1;
		need = q[2] * (q[5] != 0 ? q[5] - 1 : 0) +
		    q[1] * (q[4] != 0 ? q[4] - 1 : 0);
		if (level >= tx.mipmapLevelCount ||
		    slice >= MAX(tx.arrayLength, 1) *
		    (tx.textureType == MTLTextureTypeCube ? 6 : 1) ||
		    q[6] + q[3] > w || q[7] + q[4] > h || q[8] + q[5] > d ||
		    q[0] > b.length || need > b.length - q[0]) {
			note_op(op, "(buffer to texture) out of range: skipped");
			return (true);
		}
		if ((be = [rcb blitCommandEncoder]) != nil) {
			[be copyFromBuffer:b sourceOffset:q[0]
			    sourceBytesPerRow:q[1] sourceBytesPerImage:q[2]
			    sourceSize:MTLSizeMake(q[3], q[4], q[5])
			    toTexture:tx destinationSlice:slice
			    destinationLevel:level
			    destinationOrigin:MTLOriginMake(q[6], q[7], q[8])];
			[be endEncoding];
			texture_written(t, level, 1);
		}
		return (true);
	}
	/*
	 * 0x12d, copyFromBuffer:sourceOffset:toBuffer:destinationOffset:size:,
	 * 32 bytes: {u32 source ref, u32 destination ref, u64 source offset,
	 * destination offset, size} (seen from mtleventtest).
	 */
	if (op == 0x12d && len >= 32) {
		const uint64_t *q = (const uint64_t *)(p + 8);
		id<MTLBlitCommandEncoder> be;
		id<MTLBuffer> from, to;

		end_encoder();
		from = use_buffer(*(const uint32_t *)p);
		to = use_buffer(*(const uint32_t *)(p + 4));
		if (from == nil || to == nil || q[0] > from.length ||
		    q[2] > from.length - q[0] || q[1] > to.length ||
		    q[2] > to.length - q[1]) {
			note_op(op, "(buffer to buffer) without a buffer, or out "
			    "of range: skipped");
			return (true);
		}
		if (q[2] != 0 && (be = [rcb blitCommandEncoder]) != nil) {
			[be copyFromBuffer:from sourceOffset:q[0] toBuffer:to
			    destinationOffset:q[1] size:q[2]];
			[be endEncoding];
		}
		return (true);
	}
	/*
	 * 0x12f and (with u32 options more, not used) 0x130, copyFromTexture:
	 * sourceSlice:sourceLevel:sourceOrigin:sourceSize:toTexture:
	 * destinationSlice:destinationLevel:destinationOrigin:, 88 bytes:
	 * {u32 source ref, u32 destination ref, u64 origin x, y, z, u64 size
	 * w, h, d, u64 destination x, y, z, u16 source slice, u16 source
	 * level, u16 destination slice, u16 destination level} (read from
	 * the driver's code).
	 */
	if ((op == 0x12f || op == 0x130) && len >= 88) {
		const uint64_t *q = (const uint64_t *)(p + 8);
		const uint16_t *sl = (const uint16_t *)(p + 80);
		id<MTLBlitCommandEncoder> be;
		PVTexture *t[2];
		bool ok = true;
		int i;

		end_encoder();
		t[0] = use_texture(*(const uint32_t *)p);
		t[1] = use_texture(*(const uint32_t *)(p + 4));
		for (i = 0; i < 2 && ok; i++) {
			id<MTLTexture> tx = t[i].texture;
			const uint64_t *o = i == 0 ? q : q + 6;
			uint32_t slice = sl[2 * i], level = sl[2 * i + 1];
			uint64_t w, h, d;

			if (tx == nil || level >= tx.mipmapLevelCount ||
			    slice >= MAX(tx.arrayLength, 1) *
			    (tx.textureType == MTLTextureTypeCube ? 6 : 1)) {
				ok = false;
				break;
			}
			w = MAX(tx.width >> level, 1);
			h = MAX(tx.height >> level, 1);
			d = tx.textureType == MTLTextureType3D ?
			    MAX(tx.depth >> level, 1) : 1;
			ok = o[0] <= w && q[3] <= w - o[0] && o[1] <= h &&
			    q[4] <= h - o[1] && o[2] <= d && q[5] <= d - o[2];
		}
		if (!ok) {
			note_op(op, "(texture to texture) without a texture, or "
			    "out of range: skipped");
			return (true);
		}
		if ((be = [rcb blitCommandEncoder]) != nil) {
			[be copyFromTexture:t[0].texture sourceSlice:sl[0]
			    sourceLevel:sl[1]
			    sourceOrigin:MTLOriginMake(q[0], q[1], q[2])
			    sourceSize:MTLSizeMake(q[3], q[4], q[5])
			    toTexture:t[1].texture destinationSlice:sl[2]
			    destinationLevel:sl[3]
			    destinationOrigin:MTLOriginMake(q[6], q[7], q[8])];
			[be endEncoding];
			texture_written(t[1], sl[3], 1);
		}
		return (true);
	}
	/*
	 * 0x132, fillBuffer:range:value:, 24 bytes: {u32 buffer ref, u64
	 * offset, u64 length, u32 value} (seen from mtleventtest).
	 */
	if (op == 0x132 && len >= 24) {
		const uint64_t foff = *(const uint64_t *)(p + 4);
		const uint64_t flen = *(const uint64_t *)(p + 12);
		id<MTLBlitCommandEncoder> be;
		id<MTLBuffer> b;

		end_encoder();
		b = use_buffer(*(const uint32_t *)p);
		if (b == nil || foff > b.length || flen > b.length - foff) {
			note_op(op, "(fill) without its buffer, or out of "
			    "range: skipped");
			return (true);
		}
		if (flen != 0 && (be = [rcb blitCommandEncoder]) != nil) {
			[be fillBuffer:b range:NSMakeRange(foff, flen)
			    value:(uint8_t)*(const uint32_t *)(p + 20)];
			[be endEncoding];
		}
		return (true);
	}
	if (renc == nil) {
		static bool dumped[512];

		/* (an op's first payload, for working out its layout) */
		if (op < 512 && !dumped[op]) {
			dumped[op] = true;
			hexdump("skipped op payload", op, p, MIN(len, 128));
		}
		note_op(op, "outside a render pass: skipped");
		return (true);
	}
	switch (op) {
	case PG_VIEWPORT:
		if (len >= 48) {
			rviewport = (MTLViewport){
			    ((const double *)p)[0], ((const double *)p)[1],
			    ((const double *)p)[2], ((const double *)p)[3],
			    ((const double *)p)[4], ((const double *)p)[5] };
			rhave_viewport = true;
			[renc setViewport:rviewport];
		}
		break;
	case PG_SCISSOR:
		if (len >= 32) {
			rscissor = (MTLScissorRect){
			    ((const uint64_t *)p)[0], ((const uint64_t *)p)[1],
			    ((const uint64_t *)p)[2],
			    ((const uint64_t *)p)[3] };
			rhave_scissor = true;
			[renc setScissorRect:rscissor];
		}
		break;
	case PG_PIPELINE: {
		id<MTLRenderPipelineState> ps = len >= 4 ?
		    lookup(pipelines, rgid, *(const uint32_t *)p) : nil;

		rpipeline = ps != nil;
		if (ps != nil)
			[renc setRenderPipelineState:ps];
		if (trace && len >= 4)
			rstride = [pstrides[obj_key(rgid, *(const uint32_t *)p)]
			    unsignedLongLongValue];
		if (len >= 4 && skipping(rgid, *(const uint32_t *)p))
			rpipeline = false;
		if (len >= 4) {
			rpname = pnames[obj_key(rgid, *(const uint32_t *)p)];
			rpref = *(const uint32_t *)p;
		}
		break;
	}
	case PG_VERT_BUFFERS:
	case PG_FRAG_BUFFERS:
		bind_buffers(op == PG_VERT_BUFFERS, p, len);
		break;
	case PG_VERT_BUFFER_OFFSET:
	case PG_FRAG_BUFFER_OFFSET:
		if (len < 12)
			break;
		if (op == PG_VERT_BUFFER_OFFSET && *(const uint32_t *)p == 1)
			rvb1_off = *(const uint64_t *)(p + 4);
		if (op == PG_FRAG_BUFFER_OFFSET && *(const uint32_t *)p == 0)
			rfb0_off = *(const uint64_t *)(p + 4);
		if (op == PG_VERT_BUFFER_OFFSET && *(const uint32_t *)p == 0)
			rvb0_off = *(const uint64_t *)(p + 4);
		if (op == PG_VERT_BUFFER_OFFSET)
			[renc setVertexBufferOffset:*(const uint64_t *)(p + 4)
			    atIndex:*(const uint32_t *)p];
		else
			[renc setFragmentBufferOffset:*(const uint64_t *)(p + 4)
			    atIndex:*(const uint32_t *)p];
		break;
	case PG_FRAG_TEXTURES:
	case PG_VERT_TEXTURES:
	case PG_FRAG_SAMPLERS:
	case PG_VERT_SAMPLERS:
		bind_refs(op, p, len);
		break;
	case PG_FRAG_SAMPLERS_LOD:
	case PG_VERT_SAMPLERS_LOD:
		bind_samplers_lod(op == PG_VERT_SAMPLERS_LOD, p, len);
		break;
	case PG_CULL:
		[renc setCullMode:*(const uint32_t *)p];
		break;
	case PG_WINDING:
		[renc setFrontFacingWinding:*(const uint32_t *)p];
		break;
	case PG_FILL:
		[renc setTriangleFillMode:*(const uint32_t *)p];
		break;
	case PG_BLEND_COLOR:
		if (len >= 16)
			[renc setBlendColorRed:((const float *)p)[0]
			    green:((const float *)p)[1]
			    blue:((const float *)p)[2]
			    alpha:((const float *)p)[3]];
		break;
	case PG_DRAW_INST:
		if (rpipeline && draw_ok() && len >=8) {
			const uint16_t *h = (const uint16_t *)p;

			watch_call("inst", h[3], h[0], h[1], h[2]);
			trace_plain(h[3], h[0], h[1]);
			[renc drawPrimitives:h[3] vertexStart:h[0]
			    vertexCount:h[1] instanceCount:h[2]];
			ndraws++;
		}
		break;
	case PG_DRAW_INST_WIDE:
		if (rpipeline && draw_ok() && len >=26) {
			const uint64_t *w = (const uint64_t *)p;

			watch_call("inst-wide", *(const uint16_t *)(p + 24), w[0],
			    w[1], w[2]);
			[renc drawPrimitives:*(const uint16_t *)(p + 24)
			    vertexStart:w[0] vertexCount:w[1]
			    instanceCount:w[2]];
			ndraws++;
		}
		break;
	case PG_DRAW:
		if (rpipeline && draw_ok() && len >=8) {
			watch_call("plain", *(const uint32_t *)p,
			    *(const uint16_t *)(p + 4), *(const uint16_t *)(p + 6),
			    1);
			trace_plain(*(const uint32_t *)p,
			    *(const uint16_t *)(p + 4), *(const uint16_t *)(p + 6));
			[renc drawPrimitives:*(const uint32_t *)p
			    vertexStart:*(const uint16_t *)(p + 4)
			    vertexCount:*(const uint16_t *)(p + 6)];
			ndraws++;
		}
		break;
	case PG_DRAW_WIDE:
		if (rpipeline && draw_ok() && len >=20) {
			watch_call("plain-wide", *(const uint32_t *)p,
			    *(const uint64_t *)(p + 4), *(const uint64_t *)(p + 12),
			    1);
			[renc drawPrimitives:*(const uint32_t *)p
			    vertexStart:*(const uint64_t *)(p + 4)
			    vertexCount:*(const uint64_t *)(p + 12)];
			ndraws++;
		}
		break;
	case PG_DRAW_IDX:
		if (rpipeline && draw_ok() && len >=12)
			draw_indexed(*(const uint16_t *)p,
			    *(const uint16_t *)(p + 2), *(const uint32_t *)(p + 4),
			    *(const uint16_t *)(p + 8),
			    *(const uint16_t *)(p + 10), 1);
		break;
	case PG_DRAW_IDX_WIDE:
		if (rpipeline && draw_ok() && len >=24)
			draw_indexed(*(const uint16_t *)p,
			    *(const uint16_t *)(p + 2), *(const uint32_t *)(p + 4),
			    *(const uint64_t *)(p + 8),
			    *(const uint64_t *)(p + 16), 1);
		break;
	case PG_DRAW_IDX_INST:
		if (rpipeline && draw_ok() && len >= 14)
			draw_indexed(*(const uint16_t *)p,
			    *(const uint16_t *)(p + 2), *(const uint32_t *)(p + 4),
			    *(const uint16_t *)(p + 8),
			    *(const uint16_t *)(p + 10),
			    *(const uint16_t *)(p + 12));
		else if (rpipeline && rlimited && trace_pass &&
		    rpass_draws == first_draws + 1 && len >= 14 &&
		    *(const uint16_t *)(p + 12) == 1)
			rr_capture(*(const uint16_t *)p,
			    *(const uint16_t *)(p + 2), *(const uint32_t *)(p + 4),
			    *(const uint16_t *)(p + 8),
			    *(const uint16_t *)(p + 10), true);
		break;
	case PG_DRAW_IDX_INST_WIDE:
		if (rpipeline && draw_ok() && len >= 32)
			draw_indexed(*(const uint16_t *)p,
			    *(const uint16_t *)(p + 2), *(const uint32_t *)(p + 4),
			    *(const uint64_t *)(p + 8),
			    *(const uint64_t *)(p + 16),
			    *(const uint64_t *)(p + 24));
		break;
	case PG_DEPTH_STENCIL: {
		id<MTLDepthStencilState> s = len >= 4 ?
		    lookup(dsstates, rgid, *(const uint32_t *)p) : nil;

		/* (an unknown one: Metal's default, no test and no writes) */
		[renc setDepthStencilState:s];
		rdsref = len >= 4 ? *(const uint32_t *)p : 0;
		if (s == nil && len >= 4 && *(const uint32_t *)p != 0)
			note_op(op, "an unknown depth-stencil state: the default");
		break;
	}
	case PG_STENCIL_REF:
		if (len >= 8) {
			rsref[0] = *(const uint32_t *)p;
			rsref[1] = *(const uint32_t *)(p + 4);
			[renc setStencilFrontReferenceValue:*(const uint32_t *)p
			    backReferenceValue:*(const uint32_t *)(p + 4)];
		}
		break;
	default:
		if (op >= 0xc8) {		/* compute, blit, info */
			note_op(op, "(another encoder) not replayed yet");
			end_encoder();
		} else
			note_op(op, "not replayed yet");
		break;
	}
	return (true);
}

static void
replay_chunk(const uint8_t *d, uint64_t len)
{
	uint64_t off = 8, total;
	uint32_t op, size;

	if (len < 8)
		return;
	total = MIN(*(const uint32_t *)d, len);
	while (off + 8 <= total) {
		op = *(const uint32_t *)(d + off);
		size = *(const uint32_t *)(d + off + 4);
		if (size < 8 || off + size > total)
			break;
		/*
		 * Metal throws for what it doesn't take: the command is
		 * skipped, as a macOS program must not end the display.
		 */
		@try {
			if (!replay_op(op, d + off + 8, size - 8))
				break;
		} @catch (NSException *e) {
			note_op(op, [NSString stringWithFormat:@"threw (%@): "
			    "skipped", e.reason].UTF8String);
		}
		off += size;
	}
}

static bool
dumpable(PVTexture *t)
{
	MTLPixelFormat f = t.texture.pixelFormat;

	return (f == MTLPixelFormatBGRA8Unorm ||
	    f == MTLPixelFormatBGRA8Unorm_sRGB || f == MTLPixelFormatRGBA8Unorm);
}

/*
 * A BGRA8 (or RGBA8) render target, as a PPM in dumpdir: surfaceN.ppm for
 * guest memory, private-ADDR.ppm for a texture of the host's own (e.g.
 * WindowServer's intermediate composites), from READBACK, a shared buffer
 * the submission blitted it into (rows of 4 * width bytes).
 */
/* a half float as 0..255, clamped (no transfer function: a look, not more) */
static uint8_t
half8(uint16_t h)
{
	int e = (h >> 10) & 0x1f, m = h & 0x3ff;
	float v;

	if (e == 0)
		v = m / 1024.0f / 16384.0f;
	else if (e == 31)
		v = m != 0 ? 0 : 1;
	else
		v = (1 + m / 1024.0f) * (e >= 15 ? (float)(1 << (e - 15)) :
		    1.0f / (1 << (15 - e)));
	if (h & 0x8000)
		v = 0;
	return (v >= 1 ? 255 : (uint8_t)(v * 255 + 0.5f));
}

/*
 * PVGPU_DUMP: an RGBA16Float render target as a PPM: on an IOSurface
 * (what WindowServer composites into) surfaceN.ppm; other guest memory or
 * the host's own (RenderBox's tiles: the menu bar's text and icons, a
 * READBACK blit of it, rows of 8 * width bytes) half-ADDR-WxH.ppm.
 */
static void
dump_half(PVTexture *t, id<MTLBuffer> readback)
{
	char path[512];
	FILE *f;
	uint64_t x, y, w = t.texture.width, h = t.texture.height;
	uint64_t lit = 0, bpr = t.bytesPerRow;
	const uint8_t *bytes = t.bytes;

	if (readback != nil) {
		bytes = readback.contents;
		bpr = 8 * w;
	}
	if (bytes == NULL)
		return;
	if (t.surface != 0)
		snprintf(path, sizeof(path), "%s/surface%u.ppm", dumpdir,
		    t.surface);
	else
		snprintf(path, sizeof(path), "%s/half-%p-%llux%llu.ppm", dumpdir,
		    (__bridge void *)t, w, h);
	if ((f = fopen(path, "w")) == NULL)
		return;
	fprintf(f, "P6\n%llu %llu\n255\n", w, h);
	for (y = 0; y < h; y++)
		for (x = 0; x < w; x++) {
			const uint16_t *px = (const uint16_t *)(bytes +
			    y * bpr + 8 * x);
			uint8_t rgb[3] = { half8(px[0]), half8(px[1]),
			    half8(px[2]) };

			lit += (rgb[0] | rgb[1] | rgb[2]) > 2;
			fwrite(rgb, 1, 3, f);
		}
	fclose(f);
	printf("darwin-display-host: %s: surface %u (%llux%llu, half float): %llu "
	    "pixels lit\n", path, t.surface, w, h, lit);
}

static void
dump_texture(PVTexture *t, id<MTLBuffer> readback)
{
	char path[512], name[64];
	FILE *f;
	uint64_t x, y, w = t.texture.width, h = t.texture.height, bpr;
	bool bgra = t.texture.pixelFormat == MTLPixelFormatBGRA8Unorm ||
	    t.texture.pixelFormat == MTLPixelFormatBGRA8Unorm_sRGB;
	const uint8_t *bytes;

	/*
	 * One dump of a target a second: writing megabytes for every
	 * submission (in the completion handler) slowed a client many
	 * times over, and it never got as far as it does undisturbed.
	 */
	if (dumpdir != NULL) {
		static time_t last[4096];
		unsigned slot = (t.surface != 0 ? t.surface :
		    (unsigned)((uintptr_t)(__bridge void *)t >> 4)) % 4096;
		time_t now = time(NULL);

		if (last[slot] == now)
			return;
		last[slot] = now;
	}
	if (dumpdir != NULL && t.texture.pixelFormat ==
	    MTLPixelFormatRGBA16Float) {
		dump_half(t, readback);
		return;
	}
	/*
	 * A BGRA surface written through a texture of another shape (a
	 * kernel's RGBA32Uint view, a quarter as wide): by the surface's own
	 * size and rows, as surfaceN-as-bgra.ppm.
	 */
	if (dumpdir != NULL && t.surface != 0 && t.bytes != NULL &&
	    t.surfFormat == 0x42475241 && !dumpable(t) && t.surfWidth != 0) {
		snprintf(path, sizeof(path), "%s/surface%u-as-bgra.ppm",
		    dumpdir, t.surface);
		if ((f = fopen(path, "w")) == NULL)
			return;
		fprintf(f, "P6\n%u %u\n255\n", t.surfWidth, t.surfHeight);
		for (y = 0; y < t.surfHeight; y++)
			for (x = 0; x < t.surfWidth; x++) {
				const uint8_t *px = t.bytes +
				    y * t.bytesPerRow + 4 * x;
				uint8_t rgb[3] = { px[2], px[1], px[0] };

				fwrite(rgb, 1, 3, f);
			}
		fclose(f);
		printf("darwin-display-host: surface %u (%ux%u BGRA, rows %llu) written "
		    "through a %lux%lu texture of format %lu\n", t.surface,
		    t.surfWidth, t.surfHeight,
		    (unsigned long long)t.bytesPerRow,
		    (unsigned long)t.texture.width,
		    (unsigned long)t.texture.height,
		    (unsigned long)t.texture.pixelFormat);
		return;
	}
	if (dumpdir == NULL || !dumpable(t))
		return;
	if (t.surface != 0 && t.bytes != NULL) {
		bytes = t.bytes;
		bpr = t.bytesPerRow;
		snprintf(name, sizeof(name), "surface %u", t.surface);
		snprintf(path, sizeof(path), "%s/surface%u.ppm", dumpdir,
		    t.surface);
	} else if (t.surface == 0 && readback != nil) {
		bpr = 4 * w;
		bytes = readback.contents;
		snprintf(name, sizeof(name), "private %p", (__bridge void *)t);
		snprintf(path, sizeof(path), "%s/private-%p.ppm", dumpdir,
		    (__bridge void *)t);
	} else
		return;
	{
		uint64_t nonzero = 0, notblack = 0;
		uint32_t first = 0;

		for (y = 0; y < h; y++)
			for (x = 0; x < w; x++) {
				uint32_t v = *(const uint32_t *)(bytes +
				    y * bpr + 4 * x);

				if (v != 0 && nonzero++ == 0)
					first = v;
				if ((v & 0xffffff) != 0)
					notblack++;
			}
		printf("darwin-display-host: %s (%llux%llu): %llu pixels not 0, %llu not "
		    "black (first %#x)\n", name, w, h, nonzero, notblack, first);
	}
	if ((f = fopen(path, "w")) == NULL)
		return;
	fprintf(f, "P6\n%llu %llu\n255\n", w, h);
	for (y = 0; y < h; y++)
		for (x = 0; x < w; x++) {
			const uint8_t *px = bytes + y * bpr + 4 * x;
			uint8_t rgb[3] = { px[bgra ? 2 : 0], px[1],
			    px[bgra ? 0 : 2] };

			fwrite(rgb, 1, 3, f);
		}
	fclose(f);
}

static volatile unsigned rpending;	/* command buffers not completed */

/*
 * Timings, ns, summed over the submissions replayed: the host's CPU time
 * to encode one (with any copies in), and from its start until the GPU
 * finished it (and any copies out were made).
 */
static volatile uint64_t t_encode, t_total, t_total_max;

static uint64_t
now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec);
}

/*
 * The kernel command buffer kc (shmem a of guest gid), replayed, and
 * submission seq completed (host method 1) when the GPU is done with it,
 * from Metal's completion handler: the next submission is encoded while
 * this one runs.  False (nothing committed; the caller completes it) if
 * kc can't be read.
 */
static unsigned nseglistbad;		/* segment lists not understood */

/*
 * Where a submission's commands end in its kernel command buffer, from
 * IOGPU's segment list (the submit's second shmem), or 0 if the list
 * isn't what is known of it.  It is a chain of two kinds of parts, one
 * after another in the command buffer (darwin/tests/mtlkcprobe shows them):
 *	kernel commands (events), 24 bytes: {u64 stamp, u32 count, u32
 *	flags, u32 start, u32 end (offsets in the command buffer)}; the
 *	first part is always one, from 0, and ends at the first command if
 *	there are none;
 *	GPU work: {u64 stamp, u32 segments, u32 flags | the part's length},
 *	16 bytes, then each segment: {u64 stamp, u32 start, u32 end, u32 0,
 *	u32 0, u32 resources, u32 blocks}, 32 bytes, and its blocks, 64
 *	bytes each: 6 resource IDs, 6 u32, 6 u16, {u16 0, u16 the block's
 *	count}.
 * Flags: bit 30 kernel commands, bit 31 the last part.
 * The command buffer itself has no end mark, and the guest writes each
 * submission over the last one from the same offset: what follows a
 * shorter submission's commands is the rest of an earlier, longer one.
 */
static uint32_t
commands_end(const uint8_t *sl, uint64_t len, uint32_t first)
{
	uint32_t n, i, flags, start, end, last = 0, blocks;
	uint64_t off = 0, part;

	if (first == 0)
		return (0);
	do {
		if (off + 24 > len)
			return (0);
		n = *(const uint32_t *)(sl + off + 8);
		flags = *(const uint32_t *)(sl + off + 12);
		if ((flags & 0x40000000) != 0) {
			start = *(const uint32_t *)(sl + off + 16);
			end = *(const uint32_t *)(sl + off + 20);
			if (start != last || end < start ||
			    (off == 0 && end < first))
				return (0);
			last = end;
			off += 24;
			continue;
		}
		if (off == 0)
			return (0);
		part = off + (flags & 0x3fffffff);
		off += 16;
		for (i = 0; i < n; i++) {
			if (off + 32 > len)
				return (0);
			start = *(const uint32_t *)(sl + off + 8);
			end = *(const uint32_t *)(sl + off + 12);
			blocks = *(const uint32_t *)(sl + off + 28);
			/* one after another, from the first command on */
			if (start != last || end <= start || blocks > 64)
				return (0);
			last = end;
			off += 32 + 64 * blocks;
		}
		if (off != part)
			return (0);
	} while ((flags & 0x80000000) == 0);
	return (last);
}

static unsigned nwaits_early;		/* event waits not waited for */

/*
 * The command at off of submission seq signals an event, and GPU work
 * follows it: what came before goes to the GPU now, and the event is
 * signalled when that is done.  (Signals after the last work come with the
 * submission's completion: darwin.ko does them.)
 */
static void
replay_signal(uint64_t seq, uint32_t off)
{

	end_encoder();
	[rcb addCompletedHandler:^(id<MTLCommandBuffer> cb) {
		uint64_t ev[2] = { seq, off };

		if (cb.error != nil) {
			printf("darwin-display-host: command buffer failed: %s\n",
			    cb.error.localizedDescription.UTF8String);
			__sync_fetch_and_add(&nreplayfail, 1);
		}
		(void)host_call(HOST_EVENT, ev, 2, NULL, 0, NULL, NULL);
	}];
	[rcb commit];
	rcb = [queue commandBuffer];
}

/*
 * The command at off waits for an event.  All work runs in the order it
 * was submitted, so what an earlier submission signals has happened by
 * then.  A value still to be signalled by the CPU, or by later work, is
 * not waited for: holding this queue would hold every program's drawing.
 */
static void
replay_wait(uint32_t gid, uint64_t seq, uint32_t off)
{
	uint64_t ev[2] = { seq, off }, reached = 1;

	if (host_call(HOST_EVENT, ev, 2, &reached, 1, NULL, NULL) ==
	    KERN_SUCCESS && reached == 0 && nwaits_early++ < 20)
		printf("darwin-display-host: guest %u: work that waits for an "
		    "event not signalled yet: not waited for\n", gid);
}

static bool
replay(uint32_t gid, uint32_t kcid, uint32_t slid, uint64_t seq)
{
	uint64_t in[2] = { gid, kcid }, sin[2] = { gid, slid }, size = 0;
	mach_vm_address_t addr = 0, saddr = 0;
	mach_vm_size_t msize = 0, smsize = 0, limit;
	const uint8_t *kc;
	uint32_t off, type, csize, count, i, end = 0;
	uint64_t t0 = now_ns();
	const uint64_t ct0 = ct_ns[CT_LIB] + ct_ns[CT_RENDER] + ct_ns[CT_COMPUTE];
	const unsigned nd0 = ndraws;
	bool unsent = false;		/* work replayed: a signal follows it */

	tm_upload = tm_upload_bytes = 0;
	tm_passes = rcb_first_pass = 0;

	if (host_call(HOST_SELECT, in, 2, &size, 1, NULL, NULL) !=
	    KERN_SUCCESS || io_connect_map_memory_into_task(host, 0,
	    mach_task_self(), &addr, &msize, 1) != KERN_SUCCESS)
		return (false);
	kc = (const uint8_t *)addr;
	off = msize >= 8 ? *(const uint32_t *)(kc + 4) : (uint32_t)msize;
	if (trace && msize >= 64)
		hexdump("kernel command buffer", kcid, kc,
		    (uint32_t)MIN(msize, 384));
	if (host_call(HOST_SELECT, sin, 2, &size, 1, NULL, NULL) ==
	    KERN_SUCCESS && io_connect_map_memory_into_task(host, 0,
	    mach_task_self(), &saddr, &smsize, 1) == KERN_SUCCESS) {
		end = commands_end((const uint8_t *)saddr, smsize, off);
		/* the first list not understood, always: what it was */
		if (trace || (end == 0 && nseglistbad == 0)) {
			if (end == 0)
				printf("darwin-display-host: segment list %#x: %llu "
				    "bytes, first command at %#x\n", slid,
				    (unsigned long long)smsize, off);
			hexdump("segment list", slid, (const uint8_t *)saddr,
			    (uint32_t)MIN(smsize, end == 0 ? 512 : 96));
		}
		(void)mach_vm_deallocate(mach_task_self(), saddr, smsize);
	}
	if (end == 0 || end > msize) {
		/* as before: every command that parses, stale ones too */
		if (nseglistbad++ == 0)
			printf("darwin-display-host: guest %u: segment list %#x of "
			    "command buffer %#x not understood (end %#x, "
			    "buffer %#llx)\n", gid, slid, kcid, end,
			    (unsigned long long)msize);
		limit = msize;
	} else
		limit = end;
	if (trace)
		printf("darwin-display-host:  commands %#x..%#llx\n", off,
		    (unsigned long long)limit);
	rgid = gid;
	rcb = [queue commandBuffer];
	ruploaded = [NSMutableSet set];
	rwritten = [NSMutableSet set];
	rlevels = [NSMapTable strongToStrongObjectsMapTable];
	while (off + 8 <= limit) {
		type = *(const uint32_t *)(kc + off);
		csize = *(const uint32_t *)(kc + off + 4);
		if (type == 0 || csize < 8 || off + csize > limit)
			break;
		if (type == KC_EXEC && csize >= 12) {
			count = *(const uint32_t *)(kc + off + 8);
			for (i = 0; i < count && 12 + 8 * (i + 1) <= csize;
			    i++) {
				uint32_t rid = *(const uint32_t *)(kc + off +
				    12 + 8 * i);
				uint32_t rlen = *(const uint32_t *)(kc + off +
				    16 + 8 * i);
				uint64_t rsize;
				uint8_t *d = res_map(gid, rid, &rsize);

				if (trace)
					printf("darwin-display-host:  exec %u of %u (command "
					    "at %#x, %u bytes): resource %u, "
					    "length %u of %llu, chunk %#x %#x\n",
					    i, count, off, csize, rid, rlen,
					    (unsigned long long)(d != NULL ?
					    rsize : 0), d != NULL && rsize >= 8 ?
					    *(const uint32_t *)d : 0,
					    d != NULL && rsize >= 8 ?
					    *(const uint32_t *)(d + 4) : 0);
				if (d != NULL)
					replay_chunk(d, MIN(rlen, rsize));
			}
			unsent = true;
		} else if (type == KC_SIGNAL && csize >= 24 && unsent) {
			uint32_t next = off + csize;

			/* more work after it? */
			while (next + 8 <= limit && *(const uint32_t *)(kc +
			    next) != KC_EXEC && *(const uint32_t *)(kc + next +
			    4) >= 8)
				next += *(const uint32_t *)(kc + next + 4);
			if (next + 8 <= limit && *(const uint32_t *)(kc +
			    next) == KC_EXEC)
				replay_signal(seq, off);
		} else if (type == KC_WAIT && csize >= 24)
			replay_wait(gid, seq, off);
		off += csize;
	}
	/*
	 * (not io_connect_unmap_memory_from_task: the chunks' resources
	 * were selected since, see PVResMap)
	 */
	(void)mach_vm_deallocate(mach_task_self(), addr, msize);
	end_encoder();
	{
		NSSet *written = rwritten;
		NSMapTable *levels = rlevels;
		/* PVGPU_DUMP: the host's own targets, blitted where the CPU
		 * can read them (a private texture has no getBytes) */
		NSMapTable *readback = [NSMapTable strongToStrongObjectsMapTable];

		for (PVTexture *t in written) {
			id<MTLBuffer> b;
			id<MTLBlitCommandEncoder> be;
			bool half = t.texture.pixelFormat ==
			    MTLPixelFormatRGBA16Float;
			uint64_t bpp = half ? 8 : 4;

			/* (a half-float one of guest memory is read there) */
			if (dumpdir == NULL || t.surface != 0 ||
			    (!dumpable(t) && !half) || (half && t.bytes != NULL))
				continue;
			b = [device newBufferWithLength: bpp * t.texture.width *
			    t.texture.height options: MTLResourceStorageModeShared];
			if (b == nil || (be = [rcb blitCommandEncoder]) == nil)
				continue;
			[be copyFromTexture: t.texture sourceSlice: 0
			    sourceLevel: 0 sourceOrigin: MTLOriginMake(0, 0, 0)
			    sourceSize: MTLSizeMake(t.texture.width,
			    t.texture.height, 1) toBuffer: b
			    destinationOffset: 0
			    destinationBytesPerRow: bpp * t.texture.width
			    destinationBytesPerImage: bpp * t.texture.width *
			    t.texture.height];
			[be endEncoding];
			[readback setObject: b forKey: t];
		}

		if (rwatch != nil)
			watch_readback(rcb);
		__sync_fetch_and_add(&rpending, 1);
		for (PVTexture *t in levels)
			[t writes:1 levels:[[levels objectForKey:t]
			    unsignedIntValue]];
		const double ahead_ms = tm_ahead / 1e6, up_ms = tm_upload / 1e6;
		const double ct_ms = (ct_ns[CT_LIB] + ct_ns[CT_RENDER] +
		    ct_ns[CT_COMPUTE] - ct0) / 1e6;
		const uint64_t up_kb = tm_upload_bytes >> 10;
		const unsigned nd = ndraws - nd0, np = tm_passes;
		const uint64_t tc = now_ns();
		[rcb addCompletedHandler:^(id<MTLCommandBuffer> cb) {
			uint64_t done[2] = { seq, 0 };

			if (times != NULL)
				fprintf(times, "S %.3f %u %llu %.3f %.3f %.3f %u "
				    "%u %.3f %llu %.3f %u\n", t0 / 1e6, gid,
				    (unsigned long long)seq, ahead_ms,
				    (tc - t0) / 1e6, (now_ns() - tc) / 1e6, nd,
				    np, up_ms, (unsigned long long)up_kb, ct_ms,
				    rpending);

			if (cb.error != nil) {
				printf("darwin-display-host: command buffer failed: %s\n",
				    cb.error.localizedDescription.UTF8String);
				__sync_fetch_and_add(&nreplayfail, 1);
			} else
				__sync_fetch_and_add(&nreplayed, 1);
			/* copied textures only; the rest are the memory */
			for (PVTexture *t in levels) {
				const uint32_t mask = [[levels objectForKey:t]
				    unsignedIntValue];

				[t download:mask];
				[t writes:-1 levels:mask];
			}
			{
				uint64_t d = now_ns() - t0, m;

				if (trace)
					printf("darwin-display-host: submission %llu "
					    "(guest %u) done in %.3f ms\n",
					    (unsigned long long)seq, gid,
					    d / 1e6);
				__sync_fetch_and_add(&t_total, d);
				while ((m = t_total_max) < d &&
				    !__sync_bool_compare_and_swap(&t_total_max,
				    m, d))
					;
			}
			for (PVTexture *t in written)
				dump_texture(t, [readback objectForKey: t]);
			(void)host_call(HOST_COMPLETE, done, 2, NULL, 0, NULL,
			    NULL);
			__sync_fetch_and_sub(&rpending, 1);
		}];
	}
	[rcb commit];
	__sync_fetch_and_add(&t_encode, now_ns() - t0);
	rcb = nil;
	ruploaded = rwritten = nil;
	rlevels = nil;
	/* too many large textures waiting on the GPU: wait for it (big_limit) */
	if (big_live > big_limit && rpending > 0) {
		big_waits++;
		while (big_live > big_limit && rpending > 0)
			usleep(200);
	}
	return (true);
}

/* a message's fields (darwin_pvgpu.c, the host header) */
#define	MSG_SEQ(r)	(*(const uint64_t *)(r))
#define	MSG_GID(r)	(*(const uint32_t *)((r) + 8))
#define	MSG_KIND(r)	(*(const uint32_t *)((r) + 16))
#define	MSG_A(r)	(*(const uint32_t *)((r) + 20))
#define	MSG_NQ(r)	(*(const uint32_t *)((r) + 24))
#define	MSG_PLEN(r)	(*(const uint32_t *)((r) + 28))
#define	MSG_REF(r)	(MSG_PLEN(r) >= 4 ? *(const uint32_t *)((r) + \
			    HOST_HEADER) : 0)

/*
 * Messages taken from the kernel ahead of their turn (look_ahead), each
 * handled in order before the next wait; a nil entry was handled early.
 */
static NSMutableArray *ahead;

static bool
is_creation(uint32_t a)
{
	return (a == OBJ_TEXTURE || a == OBJ_STATE || a == OBJ_FUNCTION);
}

static void look_ahead(uint32_t gid);

#define	OBJ_RELEASED		0x103	/* {u32 ref, 0, operation, 0xc, ref} */
#define	OBJ_VIEW_RELEASED	0x106	/* {u32, u32 ref}, as 0x105 begins */
#define	VIEW_REF(r)	(MSG_PLEN(r) >= 8 ? *(const uint32_t *)((r) + \
			    HOST_HEADER + 4) : 0)

/*
 * 0x103: an object that is no texture let go.  The refs are shared, so it is
 * in the one table that has it.  The operation says which kind (0x3ed most
 * often, a function), which isn't needed.  Encoded commands keep what they
 * use.
 */
static void
object_released(uint32_t gid, uint32_t ref)
{
	NSNumber *k = obj_key(gid, ref);

	for (NSMutableDictionary *d in @[samplers, dsstates, pipelines,
	    cpipelines, functions, pnames])
		[d removeObjectForKey:k];
	[pstrides removeObjectForKey:k];
	[sdescs removeObjectForKey:k];
	[sdescs removeObjectForKey:DS_KEY(gid, ref)];
}

/* one message: an object made, or a submission replayed */
static void
handle_message(const uint8_t *rec, bool early)
{
	uint32_t kind = MSG_KIND(rec), a = MSG_A(rec), gid = MSG_GID(rec);
	uint32_t plen = MSG_PLEN(rec);
	uint64_t in[2];

	if (trace)
		printf("darwin-display-host: msg %llu: guest %u %s %#x%s%#x%s\n",
		    (unsigned long long)MSG_SEQ(rec), gid,
		    kind == MSG_SUBMIT ? "submit, queue" : "method", a,
		    kind == MSG_METHOD ? ", ref " : ", kc ", MSG_REF(rec),
		    early ? " (made before the submission before it)" : "");
	if (kind == MSG_METHOD && a == OBJ_FUNCTION)
		function_variant(gid, rec + HOST_HEADER, plen);
	else if (kind == MSG_METHOD && a == OBJ_STATE)
		state_object(gid, rec + HOST_HEADER, plen);
	else if (kind == MSG_METHOD && a == OBJ_TEXTURE)
		texture_object(gid, rec + HOST_HEADER, plen);
	else if (kind == MSG_METHOD && a == OBJ_VIEW)
		texture_view(gid, rec + HOST_HEADER, plen);
	else if (kind == MSG_METHOD && a == DEV_CREATE_RESOURCE)
		resource_made(gid, rec + HOST_HEADER, plen);
	else if (kind == MSG_METHOD && a == HOST_RES_DELETED)
		resource_deleted(gid, rec + HOST_HEADER, plen);
	else if (kind == MSG_METHOD && a == HOST_GUEST_GONE)
		guest_gone(gid);
	else if (kind == MSG_METHOD && a == HOST_SWAP)
		display_swap(rec + HOST_HEADER, plen);
	else if (kind == MSG_METHOD && a == HOST_DISPLAY)
		display_state(rec + HOST_HEADER, plen);
	else if (kind == MSG_METHOD && a == HOST_TITLE) {
		/* {u32 display, its window's title and a NUL} */
		if (display_on && plen > 4 &&
		    rec[HOST_HEADER + plen - 1] == '\0')
			pvd_title(*(const uint32_t *)(rec + HOST_HEADER),
			    (const char *)rec + HOST_HEADER + 4);
	}
	else if (kind == MSG_METHOD && a == HOST_CROP) {
		/* {u32 display, width, height[, x, y]}: the part shown */
		const uint32_t *c = (const uint32_t *)(rec + HOST_HEADER);

		if (display_on && plen >= 12)
			pvd_crop(c[0], c[1], c[2], plen >= 20 ? c[3] : 0,
			    plen >= 20 ? c[4] : 0);
	}
	else if (kind == MSG_METHOD && a == OBJ_TEXTURE_RELEASED &&
	    plen >= 4) {
		/* 0x102: a texture (0x100's) let go; the GPU keeps its own */
		if (trace)
			hexdump("texture released", MSG_REF(rec),
			    rec + HOST_HEADER, MIN(plen, 64));
		texture_dropped(obj_key(gid, MSG_REF(rec)));
		ntexreleased++;
	}
	else if (kind == MSG_METHOD && a == OBJ_VIEW_RELEASED && plen >= 8)
		/* 0x106: a texture view (0x105's) let go, and its texture
		 * with it if that was released before */
		texture_dropped(obj_key(gid, VIEW_REF(rec)));
	else if (kind == MSG_METHOD && a == OBJ_RELEASED && plen >= 4)
		object_released(gid, MSG_REF(rec));
	else if (kind == MSG_METHOD && a == 0x10a) {
		if (trace)
			hexdump("compute pipeline part", MSG_REF(rec),
			    rec + HOST_HEADER, plen);
		compute_pipeline(gid, rec + HOST_HEADER, plen);
	}
	else if (kind == MSG_METHOD && a != OBJ_TEXTURE_RELEASED) {
		/* a method not handled: said once, with its first bytes */
		static uint64_t said[0x2000 / 64];

		if (strstr(watch_draws, "copies") != NULL && plen <= 64)
			hexdump("copies: method", a, rec + HOST_HEADER, plen);
		else if (a < 0x2000 && (said[a / 64] & 1ULL << (a % 64)) == 0) {
			said[a / 64] |= 1ULL << (a % 64);
			printf("darwin-display-host: method %#x (%u bytes, waited %u) not "
			    "handled\n", a, plen, MSG_NQ(rec));
			hexdump("unhandled method", MSG_REF(rec),
			    rec + HOST_HEADER, MIN(plen, 64));
		}
	}
	/* a method whose caller waits for the answer (darwin_pvgpu.c
	 * pvgpu_method_waits; nq 1): answered now, after its handler */
	if (kind == MSG_METHOD && MSG_NQ(rec) == 1) {
		in[0] = MSG_SEQ(rec);
		in[1] = 0;
		(void)host_call(HOST_COMPLETE, in, 2, NULL, 0, NULL, NULL);
	}
	else if (kind == MSG_SUBMIT) {
		/* the kernel command buffer and IOGPU's segment list: the
		 * submit's first two u32 (shmem IDs) */
		uint32_t kcid = plen >= 4 ? *(const uint32_t *)(rec +
		    HOST_HEADER) : 0;
		uint32_t slid = plen >= 8 ? *(const uint32_t *)(rec +
		    HOST_HEADER + 4) : 0;
		uint64_t seq = MSG_SEQ(rec);

		nsubmits++;
		tm_ahead = ct_now();
		look_ahead(gid);
		tm_ahead = ct_now() - tm_ahead;
		/* the replay completes it when the GPU is done */
		if (plen < 4 || !replay(gid, kcid, slid, seq)) {
			in[0] = seq;
			in[1] = 0;
			(void)host_call(HOST_COMPLETE, in, 2, NULL, 0, NULL,
			    NULL);
		}
	}
}

/*
 * Before guest GID's submission is replayed: the objects it makes just
 * AFTER submitting, made first.  WindowServer's driver sends the 0x100 of
 * a memoryless texture (a render pass's second color attachment) right
 * after the submission that names it, under a ref that a texture it has
 * dropped had before; replayed in arrival order, the pass got the old
 * texture, its formats no longer matched the pipeline's, and Indium
 * dropped the pass -- the one that composites the Language Chooser's
 * window, so the screen stayed black.  A host that handles methods as
 * they come and runs submissions later, as a paravirtual device does,
 * never sees that order.  So: what is queued, or comes within a tick, up
 * to the guest's next submission, is taken; the creations in it of refs
 * the guest did not release first are made now, the rest wait their turn.
 *
 * All objects share the refs, but only a texture's or a view's release
 * (0x102, 0x106) makes a texture wait, and only another object's (0x103) a
 * state object or function: they are kept apart here, so the release of the
 * one leaves the other alone.  A texture that had waited for a pipeline's release was
 * missing from the submission's render pass, which was dropped.
 *
 * A pipeline names its functions by ref, so once a function waits, the
 * pipelines after it wait too.  Made at once they had no function, or the
 * one that had the ref before, and what they draw was missing until macOS
 * was started again: a button, a text field's text, the wallpaper.
 */
static void
look_ahead(uint32_t gid)
{
	static uint8_t rec[4096];
	NSMutableSet *textures_released = [NSMutableSet set];
	NSMutableSet *others_released = [NSMutableSet set];
	uint64_t in[1];
	uint32_t len;
	NSUInteger i;
	bool function_waits = false;

	while (ahead.count < 64) {
		in[0] = 1;
		len = sizeof(rec);
		if (host_call(HOST_WAIT, in, 1, NULL, 0, rec, &len) !=
		    KERN_SUCCESS)
			break;
		[ahead addObject:[NSData dataWithBytes:rec length:len]];
		if (MSG_KIND(rec) == MSG_SUBMIT && MSG_GID(rec) == gid)
			break;
	}
	for (i = 0; i < ahead.count; i++) {
		const uint8_t *r;

		if (ahead[i] == [NSNull null])
			continue;
		r = [ahead[i] bytes];
		if (MSG_GID(r) != gid)
			continue;
		if (MSG_KIND(r) == MSG_SUBMIT)
			break;
		if (MSG_KIND(r) != MSG_METHOD)
			continue;
		if (MSG_A(r) == OBJ_TEXTURE_RELEASED)
			[textures_released addObject:@(MSG_REF(r))];
		else if (MSG_A(r) == OBJ_VIEW_RELEASED)
			[textures_released addObject:@(VIEW_REF(r))];
		else if (MSG_A(r) == OBJ_RELEASED)
			[others_released addObject:@(MSG_REF(r))];
		else if (!is_creation(MSG_A(r)))
			continue;
		else if ([MSG_A(r) == OBJ_TEXTURE ? textures_released :
		    others_released containsObject:@(MSG_REF(r))]) {
			if (MSG_A(r) == OBJ_FUNCTION)
				function_waits = true;
		} else if (MSG_A(r) == OBJ_STATE && function_waits)
			printf("darwin-display-host: state object %#x waits for a "
			    "function before it\n", MSG_REF(r));
		else {
			handle_message(r, true);
			ahead[i] = [NSNull null];
		}
	}
}

/*
 * Guest GID's pass names texture REF, which it has not: its creation is
 * among the messages waiting, or not here yet (look_ahead waits a tick
 * only).  Made now; without it the pass would be dropped.  Given up at the
 * guest's next submission, at a release of REF, or after 50 ms.
 */
static void
late_texture(uint32_t gid, uint32_t ref)
{
	static uint8_t rec[4096];
	const uint64_t start = ct_now();
	const NSUInteger here = ahead.count;
	uint64_t in[1];
	uint32_t len;

	for (NSUInteger i = 0;; i++) {
		const uint8_t *r;

		while (i >= ahead.count) {
			if (ct_now() - start > 50000000)
				return;
			in[0] = 5;
			len = sizeof(rec);
			if (host_call(HOST_WAIT, in, 1, NULL, 0, rec, &len) ==
			    KERN_SUCCESS)
				[ahead addObject:[NSData dataWithBytes:rec
				    length:len]];
			else if (stop)
				return;
		}
		if (ahead[i] == [NSNull null])
			continue;
		r = [ahead[i] bytes];
		if (MSG_GID(r) != gid)
			continue;
		if (MSG_KIND(r) == MSG_SUBMIT)
			return;
		if (MSG_KIND(r) != MSG_METHOD)
			continue;
		/* a view's release now would come after, and take the new one */
		if (MSG_A(r) == OBJ_VIEW_RELEASED && VIEW_REF(r) == ref)
			return;
		if (MSG_REF(r) != ref)
			continue;
		if (MSG_A(r) == OBJ_TEXTURE_RELEASED)
			return;
		if (MSG_A(r) == OBJ_TEXTURE) {
			printf("darwin-display-host: texture %#x made for a pass: it %s\n",
			    ref, i < here ? "was waiting" : "came late");
			handle_message(r, true);
			ahead[i] = [NSNull null];
			return;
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
	{
		struct sigaction sa;

		memset(&sa, 0, sizeof(sa));
		sa.sa_sigaction = on_fault;
		sa.sa_flags = SA_SIGINFO;
		sigaction(SIGSEGV, &sa, NULL);
		sigaction(SIGBUS, &sa, NULL);
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	end = argc > 1 ? time(NULL) + atoi(argv[1]) : 0;
	device = MTLCreateSystemDefaultDevice();
	if (device == nil) {
		fprintf(stderr, "darwin-display-host: no Metal device\n");
		return (1);
	}
	functions = [NSMutableDictionary dictionary];
	ahead = [NSMutableArray array];
	pipelines = [NSMutableDictionary dictionary];
	pnames = [NSMutableDictionary dictionary];
	if (getenv("PVGPU_SKIP") != NULL)
		strlcpy(skip_draws, getenv("PVGPU_SKIP"), sizeof(skip_draws));
	/* the watch from the start too: a session's first draws */
	{
		FILE *f = fopen("/var/run/pvgpu-watch", "r");

		if (f != NULL) {
			if (fgets(watch_draws, sizeof(watch_draws), f) == NULL)
				watch_draws[0] = '\0';
			watch_draws[strcspn(watch_draws, "\r\n")] = '\0';
			fclose(f);
		}
	}
	if (access("/var/run/pvgpu-times", F_OK) == 0 &&
	    (times = fopen("/var/tmp/pvgpu-times", "w")) != NULL)
		setvbuf(times, NULL, _IOLBF, 0);
	signal(SIGUSR1, on_usr1);
	first_env = first_draws = getenv("PVGPU_FIRST") != NULL ?
	    (unsigned)atoi(getenv("PVGPU_FIRST")) : 0;
	cpipelines = [NSMutableDictionary dictionary];
	libcache = [NSMutableDictionary dictionary];
	rpcache = [NSMutableDictionary dictionary];
	cpcache = [NSMutableDictionary dictionary];
	textures = [NSMutableDictionary dictionary];
	pools = [NSMutableDictionary dictionary];
	resmaps = [NSMutableDictionary dictionary];
	resobjs = [NSMutableDictionary dictionary];
	buffers = [NSMutableDictionary dictionary];
	samplers = [NSMutableDictionary dictionary];
	dsstates = [NSMutableDictionary dictionary];
	queue = [device newCommandQueue];
	dumpdir = getenv("PVGPU_DUMP");
	force_copy = getenv("PVGPU_COPY") != NULL;
	own_memoryless = getenv("PVGPU_OWN_MEMORYLESS") != NULL;
	trace = getenv("PVGPU_TRACE") != NULL;
	big_log = getenv("PVGPU_BIG") != NULL;
	if (getenv("PVGPU_BIG_LIMIT") != NULL)
		big_limit = (unsigned)atoi(getenv("PVGPU_BIG_LIMIT"));
	host_get_io_master(mach_host_self(), &main_port);
	io_service_get_matching_service_bin(main_port, m,
	    match1(m, "IOProviderClass", "AppleParavirtGPUHost"), &svc);
	kr = io_service_open_extended(svc, mach_task_self(), 0, ndr, NULL, 0,
	    &result, &host);
	if (svc == MACH_PORT_NULL || kr != KERN_SUCCESS || result != 0) {
		fprintf(stderr, "darwin-display-host: no host connection (0x%x, 0x%x)\n",
		    kr, result);
		return (1);
	}
	printf("darwin-display-host: attached; Metal device %s\n",
	    device.name.UTF8String);
	/*
	 * The displays' windows: the built-in display's now (darwin_pvgpu.c's
	 * mode: 2880x1800), the others' as they are plugged in (HOST_DISPLAY)
	 */
	display_on = getenv("PVGPU_NODISPLAY") == NULL &&
	    pvd_init(display_input) == 0 && pvd_open(0, 2880, 1800) == 0;
	while (!stop && (end == 0 || time(NULL) < end)) {
		@autoreleasepool {
		static time_t said, ct_said;
		static unsigned ct_last;

		/* the compiling's time, every 10 s while there is more */
		if (time(NULL) >= ct_said + 10 &&
		    ct_n[0] + ct_n[1] + ct_n[2] != ct_last) {
			ct_said = time(NULL);
			ct_last = ct_n[0] + ct_n[1] + ct_n[2];
			printf("darwin-display-host: compiling:");
			for (int k = 0; k < CT_KINDS; k++)
				printf(" %u %s, %llu ms;", ct_n[k],
				    ct_names[k],
				    (unsigned long long)(ct_ns[k] / 1000000));
			printf(" made before: %u, %u, %u\n", nlibcached,
			    nrpcached, ncpcached);
		}

		/* PVGPU_TRACE: what is held, every 10 s */
		if (trace && time(NULL) >= said + 10) {
			said = time(NULL);
			printf("darwin-display-host: held: %lu mappings, %llu MB (%lu "
			    "made); %lu textures, %lu buffers, %u submissions, "
			    "%u pending\n", maps_live,
			    (unsigned long long)(maps_bytes >> 20), maps_made,
			    (unsigned long)textures.count,
			    (unsigned long)buffers.count, nsubmits, rpending);
		}
		surface_memory_sweep();
		/* what look_ahead took first, in order */
		if (ahead.count != 0) {
			id m = ahead[0];

			[ahead removeObjectAtIndex:0];
			if (m != [NSNull null])
				handle_message([m bytes], false);
			continue;
		}
		in[0] = 500;
		len = sizeof(rec);
		kr = host_call(HOST_WAIT, in, 1, NULL, 0, rec, &len);
		if (kr == (kern_return_t)0xe00002d6)	/* timeout */
			continue;
		/* aborted: a signal (SIGUSR1, PVGPU_SKIP's file) came in the
		 * wait; SIGINT and SIGTERM end the loop through stop */
		if (kr == (kern_return_t)0xe00002eb && !stop) {
			if (skip_reread)
				skip_load();
			continue;
		}
		if (kr != KERN_SUCCESS) {
			fprintf(stderr, "darwin-display-host: wait: 0x%x\n", kr);
			break;
		}
		handle_message(rec, false);
		}
	}
	/* what the GPU still runs completes before the host goes */
	for (int i = 0; rpending != 0 && i < 500; i++)
		usleep(10000);
	if (nseglistbad != 0)
		printf("darwin-display-host: %u submissions' segment lists not "
		    "understood: all the commands in their buffers were "
		    "replayed\n", nseglistbad);
	printf("darwin-display-host: %u metallibs loaded (%u failed), %u functions, "
	    "%u render pipelines (%u failed), %u textures (%u failed), %u "
	    "buffers, %u samplers, %u depth-stencil states; %u submissions: "
	    "%u replayed (%u failed), "
	    "%u draws, %u dispatches; copied (not on guest memory): %u "
	    "textures, %u buffers\n",
	    nlibs, nlibfail, nfuncs, npipes, npipefail, ntextures, ntexfail,
	    nbuffers, nsamplers, ndsstates, nsubmits, nreplayed, nreplayfail,
	    ndraws,
	    ndispatches,
	    ntexcopied, nbufcopied);
	printf("darwin-display-host: let go: %u resources, %u textures; held now: %lu "
	    "resource mappings, %lu textures, %lu buffers; %u guests gone; "
	    "guest memory mapped: %lu mappings, %llu MB (%lu made)\n",
	    nresdeleted,
	    ntexreleased, (unsigned long)resmaps.count,
	    (unsigned long)textures.count, (unsigned long)buffers.count,
	    nguestsgone, maps_live, (unsigned long long)(maps_bytes >> 20),
	    maps_made);
	printf("darwin-display-host: host-owned textures of a million pixels or more: "
	    "%u held at most, the GPU waited for %u times; %u memoryless "
	    "textures shared %u of the host's at most\n", big_most,
	    big_waits, nmemoryless, npooled_most);
	if (display_on)
		printf("darwin-display-host: display: %u swaps, %u surfaces made buffers "
		    "(%u failed), %llu frames shown; %u input events (%u "
		    "failed)\n", nswaps, nswapsurfaces, nswapfail,
		    (unsigned long long)pvd_shown(), ninput, ninputfail);
	if (nreplayed + nreplayfail != 0)
		printf("darwin-display-host: per submission (%s): encode %.3f ms, until "
		    "done %.3f ms (max %.3f)\n", force_copy ? "PVGPU_COPY" :
		    "zero-copy",
		    t_encode / 1e6 / (nreplayed + nreplayfail),
		    t_total / 1e6 / (nreplayed + nreplayfail), t_total_max / 1e6);
	io_service_close(host);
	}
	return (0);
}
