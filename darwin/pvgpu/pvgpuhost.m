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
 *   - render pipelines (driver method 0x101, type 0xe): Metal's serialized
 *     descriptor decoded (see ser_node) and the pipeline made from the
 *     functions above;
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

#define	HOST_SELECT_SURFACE 4

/* IOGPU's resource create, and the driver's object methods */
#define	DEV_CREATE_RESOURCE 9
#define	OBJ_STATE	0x101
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

/* functions and pipelines by (guest, ref) */
static id
lookup(NSDictionary *dict, uint32_t gid, uint32_t ref)
{

	return (dict[@[@(gid), @(ref)]]);
}

static NSMutableDictionary *pipelines;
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
			printf("pvgpuhost: render pipeline key %u (= %llu) not "
			    "applied\n", k, (unsigned long long)root.v[k]);
		}
	return (rp);
}

/*
 * 0x101, a state object: {u32 ref, then the serializer's operation {u32
 * type, u32 size, u32 ref, ...}}.  Type 0xe, a render pipeline: {..., u32
 * length, the serialized descriptor}.
 */
#define	OP_RENDER_PIPELINE	0xe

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
	if (type != OP_RENDER_PIPELINE || len < 20)
		return;
	dlen = *(const uint32_t *)(p + 16);
	if (dlen > len - 20)
		return;
	rp = render_descriptor(gid, p + 20, dlen);
	if (rp == nil) {
		fprintf(stderr, "pvgpuhost: pipeline %#x: descriptor not read\n",
		    ref);
		npipefail++;
		return;
	}
	if (rp.vertexFunction == nil) {
		fprintf(stderr, "pvgpuhost: pipeline %#x (%s): no vertex "
		    "function\n", ref, rp.label.UTF8String);
		npipefail++;
		return;
	}
	ps = [device newRenderPipelineStateWithDescriptor:rp error:&err];
	printf("pvgpuhost: pipeline %#x %s: %s, %s + %s, color0 %lu, "
	    "%lu samples%s%s\n", ref, ps != nil ? "made" : "NOT made",
	    rp.label.UTF8String, rp.vertexFunction.name.UTF8String,
	    rp.fragmentFunction != nil ? rp.fragmentFunction.name.UTF8String :
	    "(none)", (unsigned long)rp.colorAttachments[0].pixelFormat,
	    (unsigned long)rp.rasterSampleCount, ps == nil ? ": " : "",
	    ps == nil ? err.localizedDescription.UTF8String : "");
	if (ps == nil) {
		npipefail++;
		return;
	}
	pipelines[@[@(gid), @(ref)]] = ps;
	npipes++;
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
	return (td);
}

/*
 * A texture on a guest IOSurface.  Indium can't make a buffer on our
 * mapping of the surface (newBufferWithBytesNoCopy isn't implemented),
 * so the texture is the host's own, copied from the surface before a
 * command buffer that uses it and back after.
 */
@interface PVSurfaceTexture : NSObject
@property (strong) id<MTLTexture> texture;
@property uint32_t surface;
@property uint8_t *bytes;		/* our mapping of the surface */
@property uint64_t bytesPerRow;
@end

@implementation PVSurfaceTexture
- (void)upload
{
	[self.texture replaceRegion:MTLRegionMake2D(0, 0, self.texture.width,
	    self.texture.height) mipmapLevel:0 withBytes:self.bytes
	    bytesPerRow:self.bytesPerRow];
}

- (void)download
{
	[self.texture getBytes:self.bytes bytesPerRow:self.bytesPerRow
	    fromRegion:MTLRegionMake2D(0, 0, self.texture.width,
	    self.texture.height) mipmapLevel:0];
}
@end

static NSMutableDictionary *textures;	/* (guest, ref): PVSurfaceTexture */
static unsigned ntextures, ntexfail;

/*
 * Method 9, a resource made: {u32 its ID, u32 type, u64 GPU address},
 * then IOGPU's arguments (0x70 bytes; a texture on an IOSurface, type
 * 0x82, has the surface's ID at 0x38) and the driver's operation: for an
 * IOSurface texture {u32 0xc, u32 0x30, u32 texture ref, the texture
 * descriptor (32), u16 plane, u16 rotation}.
 */
#define	RES_IOSURFACE		0x82
#define	RES_ARGS		0x70
#define	RES_ARG_SURFACE		0x38
#define	OP_IOSURFACE_TEXTURE	0xc

static void
resource_made(uint32_t gid, const uint8_t *p, uint32_t len)
{
	const uint8_t *in = p + 16, *op;
	uint64_t sin[1], sout[5];
	uint32_t n = 5, ref, sid, type;
	mach_vm_address_t addr = 0;
	mach_vm_size_t msize = 0;
	MTLTextureDescriptor *td;
	PVSurfaceTexture *st;
	id<MTLTexture> tex;

	if (len < 16 + RES_ARGS + 12)
		return;
	type = *(const uint32_t *)(p + 4);
	op = in + RES_ARGS;
	if (type != RES_IOSURFACE ||
	    *(const uint32_t *)op != OP_IOSURFACE_TEXTURE ||
	    len < 16 + RES_ARGS + 0x30)
		return;
	ref = *(const uint32_t *)(op + 8);
	sid = *(const uint32_t *)(in + RES_ARG_SURFACE);
	td = texture_descriptor(op + 12);
	sin[0] = sid;
	if (host_call(HOST_SELECT_SURFACE, sin, 1, sout, n, NULL, NULL) !=
	    KERN_SUCCESS || io_connect_map_memory_into_task(host, 0,
	    mach_task_self(), &addr, &msize, 1) != KERN_SUCCESS) {
		fprintf(stderr, "pvgpuhost: texture %#x: surface %u not "
		    "mapped\n", ref, sid);
		ntexfail++;
		return;
	}
	/* the mapping stays: the texture is copied to and from it */
	td.storageMode = MTLStorageModeShared;
	tex = [device newTextureWithDescriptor:td];
	printf("pvgpuhost: texture %#x %s: surface %u, %llux%llu, format "
	    "%lu, %llu bytes per row\n", ref, tex != nil ? "made" : "NOT made",
	    sid, sout[1], sout[2], (unsigned long)td.pixelFormat, sout[3]);
	if (tex == nil || sout[3] * td.height > msize) {
		ntexfail++;
		return;
	}
	st = [PVSurfaceTexture new];
	st.texture = tex;
	st.surface = sid;
	st.bytes = (uint8_t *)addr;
	st.bytesPerRow = sout[3];
	textures[@[@(gid), @(ref)]] = st;
	ntextures++;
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
	pipelines = [NSMutableDictionary dictionary];
	textures = [NSMutableDictionary dictionary];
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
		else if (kind == MSG_METHOD && a == OBJ_STATE)
			state_object(gid, rec + HOST_HEADER, plen);
		else if (kind == MSG_METHOD && a == DEV_CREATE_RESOURCE)
			resource_made(gid, rec + HOST_HEADER, plen);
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
	    "%u render pipelines (%u failed), %u surface textures (%u "
	    "failed), %u submissions completed\n", nlibs, nlibfail, nfuncs,
	    npipes, npipefail, ntextures, ntexfail, nsubmits);
	io_service_close(host);
	}
	return (0);
}
