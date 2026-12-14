/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * The paravirtual GPU and its display, as a macOS virtual machine's I/O
 * Registry has them (Virtualization.framework's guests): what Apple's
 * AppleParavirtGPUIOGPUFamily.kext and IOMobileFramebuffer.framework look
 * for.  The Apple root draws through Apple's paravirtual Metal driver, and
 * darwin.ko takes the GPU's side (memory apple-root-gpu-paravirt in the
 * project notes: the commands go to a helper on the Darling stack).
 *
 *	device-tree		the platform expert (darwin_iokit.c)
 *	  arm-io		AppleARMIO
 *	    gpu			AppleARMIODevice, "paravirtualizedgraphics,gpu"
 *	      AppleParavirtGPU	IOAccelerator (IOService plane only)
 *	        AppleParavirtFramebuffer   an IOMobileFramebuffer
 *
 * The class names are the ones Apple's user side has strings for
 * (AppleParavirtFramebuffer, AppleParavirtDeviceUserClient); the
 * kexts' code isn't in the root, so the classes' places are a guess.
 * CoreBrightness's VMBrtControl also looks for AppleParavirtDisplay
 * services, which aren't here yet.
 *
 * The framebuffer's user client answers what IOMobileFramebufferOpen
 * needs first: the display size (8), the layer's default surface (83,
 * GetLayerDefaultSurface: a send right to an IOSurface darwin.ko owns,
 * 1920x1080 BGRA, which IOMFB then looks up with
 * IOSurfaceLookupFromMachPort), the current mode (79, GetBlock's
 * block 0x41) and the digital out state (25, on).  Every other method
 * is the stub's.  The supported modes
 * are the entry's TimingElements and ColorElements (one each).
 *
 * IOMobileFramebuffer.framework's getDisplayListNumber counts the
 * displays: each child of IODeviceTree:/arm-io whose device_type is
 * "display-subsystem" or "ext-display-subsystem" is one, and a child whose
 * compatible is "paravirtualizedgraphics,gpu" adds the DisplayPortCount
 * (a 32-bit number) of every AppleParavirtGPU service.  It then waits for
 * that many IOMobileFramebuffer services (an IOServiceFirstMatch
 * notification, so they have to be there when it looks: mach.ko never
 * publishes later).  For each one iomfb_match_callback reads "dfr" (the
 * Touch Bar) and "AppleTV" (booleans), "external" (boolean) and "primary"
 * (a number): a built-in one is "primary", or "primary-<n>" if primary
 * is n, not 0.  QuartzCore's display lookup (IOMobileFramebufferCreate-
 * DisplayList, then a name compare) wants its primary display 0 named
 * just "primary", so primary is 0 here.
 *
 * The GPU's personality (AppleParavirtGPUIOGPUFamily's Info.plist) gives
 * it MetalPluginName and MetalPluginClassName, which Metal uses to load
 * AppleParavirtGPUMetalIOGPUFamily.bundle.  The GPU's user client
 * (AppleParavirtDeviceUserClient, which Metal opens as type 5) answers the
 * device info (265), the dirty ring's traps (0x101, 0x102) and IOGPU's
 * command and notification queues (7, 16, 28); the framebuffer's, the
 * methods above.  Every other call goes to darwin_iokit.c's stub: it
 * succeeds with nothing in it and is logged once, to learn what's needed.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/rwlock.h>
#include <sys/sx.h>

#include <vm/vm.h>
#include <vm/vm_param.h>
#include <vm/pmap.h>
#include <vm/vm_extern.h>
#include <vm/vm_map.h>
#include <vm/vm_object.h>
#include <vm/vm_page.h>
#include <vm/vm_pager.h>

#include <machine/atomic.h>

#include <sys/mach/iokit.h>

#include <compat/darwin/darwin.h>

#define	ENTRY_CLASSES(c)	c "\0IOService\0IORegistryEntry\0"

static struct darwin_iokit_stub darwin_pvgpu_accel = {
	.cls = "AppleParavirtDeviceUserClient",
};
static struct darwin_iokit_stub darwin_pvgpu_fb = {
	.cls = "IOMobileFramebufferUserClient",
};

/*
 * The display: one mode, and its framebuffer, an IOSurface darwin.ko
 * owns (the layer's default surface).
 */
#define	PVGPU_WIDTH	1920
#define	PVGPU_HEIGHT	1080
#define	PVGPU_FORMAT	0x42475241	/* 'BGRA' */

/* IOMobileFramebufferUserClient's methods (IOMobileFramebuffer.framework) */
#define	IOMFB_M_DISPLAY_SIZE	8	/* -> width, height */
#define	IOMFB_M_DIGITAL_OUT_STATE 25	/* -> state; 0 is off */
#define	IOMFB_M_GET_BLOCK	79	/* type, ... -> the block */
#define	IOMFB_M_LAYER_SURFACE	83	/* layer -> a port to its surface */

/*
 * GetBlock's block 0x41 (44 bytes), IOMobileFramebufferGetDigitalOutMode's:
 * the current color mode's ID at 4, the timing mode's at 8.
 */
#define	IOMFB_BLOCK_DIGITAL_OUT_MODE	0x41
#define	IOMFB_BLOCK_DIGITAL_OUT_SIZE	44

/* The one mode: its timing and color element IDs */
#define	PVGPU_TIMING_ID		1
#define	PVGPU_COLOR_ID		1
#define	PVGPU_RATE		(60 << 16)	/* 16.16, as PreciseSyncRate */

static struct darwin_surface *darwin_pvgpu_surface;

struct darwin_pvgpu_conn {
	uint32_t	type;
};

static int
darwin_pvgpu_fb_open(void *arg __unused, uint32_t type,
    struct proc *p __unused, void **privp)
{
	struct darwin_pvgpu_conn *pc;

	pc = malloc(sizeof(*pc), M_TEMP, M_WAITOK | M_ZERO);
	pc->type = type;
	*privp = pc;
	return (0);
}

static void
darwin_pvgpu_fb_close(void *priv)
{

	free(priv, M_TEMP);
}

static int
darwin_pvgpu_fb_method(void *priv, struct iokit_call *c)
{
	struct darwin_pvgpu_conn *pc = priv;
	uint32_t name;

	switch (c->selector) {
	case IOMFB_M_DISPLAY_SIZE:
		if (c->scalar_out_cnt < 2)
			break;
		c->scalar_out[0] = PVGPU_WIDTH;
		c->scalar_out[1] = PVGPU_HEIGHT;
		c->scalar_out_cnt = 2;
		c->struct_out_size = 0;
		return (0);
	case IOMFB_M_DIGITAL_OUT_STATE:
		/*
		 * On.  QuartzCore polls it every 50 us, up to a second at a
		 * time, until it isn't 0 (16,000 calls in 25 s with the stub's
		 * 0).
		 */
		if (c->scalar_out_cnt < 1)
			break;
		c->scalar_out[0] = 1;
		c->scalar_out_cnt = 1;
		c->struct_out_size = 0;
		return (0);
	case IOMFB_M_GET_BLOCK:
		if (c->scalar_in_cnt < 1 ||
		    c->scalar_in[0] != IOMFB_BLOCK_DIGITAL_OUT_MODE ||
		    c->struct_out_size < 12)
			break;
		memset(c->struct_out, 0, c->struct_out_size);
		((uint32_t *)c->struct_out)[1] = PVGPU_COLOR_ID;
		((uint32_t *)c->struct_out)[2] = PVGPU_TIMING_ID;
		c->struct_out_size = MIN(c->struct_out_size,
		    IOMFB_BLOCK_DIGITAL_OUT_SIZE);
		c->scalar_out_cnt = 0;
		return (0);
	case IOMFB_M_LAYER_SURFACE:
		if (c->scalar_out_cnt < 1 || darwin_pvgpu_surface == NULL)
			break;
		name = darwin_iosurface_port(darwin_pvgpu_surface);
		if (name == 0)
			return (0xe00002bd);		/* kIOReturnNoMemory */
		c->scalar_out[0] = name;
		c->scalar_out_cnt = 1;
		c->struct_out_size = 0;
		return (0);
	}
	return (darwin_iokit_stub_method(&darwin_pvgpu_fb, pc->type, c));
}

static void
dict_num(struct iokit_value *d, const char *key, uint64_t v)
{

	iokit_value_dict_set(d, key, iokit_value_number(v, 32));
}

/* {Active, Total, FrontPorch, SyncWidth, BackPorch} of one direction */
static struct iokit_value *
mode_attrs(uint32_t active, uint32_t front, uint32_t sync, uint32_t back)
{
	struct iokit_value *d = iokit_value_dict();

	dict_num(d, "Active", active);
	dict_num(d, "FrontPorch", front);
	dict_num(d, "SyncWidth", sync);
	dict_num(d, "BackPorch", back);
	dict_num(d, "Total", active + front + sync + back);
	return (d);
}

/*
 * The framebuffer's modes, as IOMobileFramebufferGetSupported-
 * DigitalOutModes reads them (its properties TimingElements and
 * ColorElements) and QuartzCore parses them: 1920x1080 at 60 Hz, the
 * preferred one, and 1280x720 (CEA-861's timings, rates 16.16), with
 * one color mode, 8-bit RGB, SDR.
 */
/* A TimingElements entry: one CEA-861 timing at 60 Hz, color mode 1. */
static struct iokit_value *
mode_timing(uint32_t id, uint32_t w, uint32_t hfp, uint32_t hsync,
    uint32_t hbp, uint32_t h, uint32_t vfp, uint32_t vsync, uint32_t vbp,
    uint32_t pclk, bool preferred, uint32_t score)
{
	struct iokit_value *t, *cmodes, *cm;

	cm = iokit_value_dict();
	dict_num(cm, "ID", PVGPU_COLOR_ID);
	dict_num(cm, "Score", score);
	cmodes = iokit_value_array();
	iokit_value_array_add(cmodes, cm);

	t = iokit_value_dict();
	dict_num(t, "ID", id);
	iokit_value_dict_set(t, "HorizontalAttributes",
	    mode_attrs(w, hfp, hsync, hbp));
	iokit_value_dict_set(t, "VerticalAttributes",
	    mode_attrs(h, vfp, vsync, vbp));
	dict_num(t, "PreciseSyncRate", PVGPU_RATE);
	dict_num(t, "SyncRate", PVGPU_RATE);
	dict_num(t, "PixelClock", pclk);
	dict_num(t, "Score", score);
	iokit_value_dict_set(t, "IsVirtual", iokit_value_bool(false));
	iokit_value_dict_set(t, "IsPreferred", iokit_value_bool(preferred));
	iokit_value_dict_set(t, "IsOverscanned", iokit_value_bool(false));
	iokit_value_dict_set(t, "ColorModes", cmodes);
	return (t);
}

/*
 * Two timings: QuartzCore parses a display's modes only if it has more
 * than one color element or at least two timings (its mode builder skips
 * the parse otherwise, and the display keeps no mode at all).
 */
static void
darwin_pvgpu_modes(struct iokit_object *fb)
{
	struct iokit_value *timings, *colors, *col;

	timings = iokit_value_array();
	iokit_value_array_add(timings, mode_timing(PVGPU_TIMING_ID,
	    PVGPU_WIDTH, 88, 44, 148, PVGPU_HEIGHT, 4, 5, 36, 148500000,
	    true, 100));
	iokit_value_array_add(timings, mode_timing(PVGPU_TIMING_ID + 1,
	    1280, 110, 40, 220, 720, 5, 5, 20, 74250000, false, 50));
	iokit_entry_set_property(fb, "TimingElements", timings);

	col = iokit_value_dict();
	dict_num(col, "ID", PVGPU_COLOR_ID);
	dict_num(col, "Score", 100);
	dict_num(col, "PixelEncoding", 0);	/* RGB */
	dict_num(col, "Depth", 8);
	dict_num(col, "Colorimetry", 0);
	dict_num(col, "EOTF", 0);		/* SDR */
	dict_num(col, "DynamicRange", 0);
	iokit_value_dict_set(col, "IsVirtual", iokit_value_bool(false));
	colors = iokit_value_array();
	iokit_value_array_add(colors, col);
	iokit_entry_set_property(fb, "ColorElements", colors);
}

/*
 * The GPU's user client (AppleParavirtDeviceUserClient; the Metal plugin
 * opens connect type 5).  Method 265 is -[AppleParavirtDevice
 * setupDeviceInfo]'s: 292 bytes, the host GPU's device info (236 bytes)
 * and the protocol features (56), laid out as the plugin's ivar types
 * give them:
 *
 *   device info: 45 four-byte values (u32 or float: MSAASamples,
 *     D24S8Supported, ... HostGPUFamilies, HostChipID), then a "Defined"
 *     byte for each (0: the plugin's default), then at 0xe4 and 0xe8
 *     MaxMetalShaderVersionMajor and Minor, which setupCompiler needs
 *     at least 2.
 *   features (APVFeatures): valid, unsupported, nine more flags, then
 *     maxFIFOCount and s8ByteCountForD32S8 (u32 at 12 and 16), then 35
 *     flags.
 *
 * For now nothing is defined but the shader version (3.2) and the
 * features' valid bit: the plugin's defaults and the plainest protocol.
 * Every other method is the stub's.
 */
#define	PVGPU_UC_DEVICE_INFO	265
#define	PVGPU_DEVINFO_SIZE	236
#define	PVGPU_FEATURES_SIZE	56
#define	PVGPU_DEVINFO_SHADER_MAJOR 0xe4
#define	PVGPU_DEVINFO_SHADER_MINOR 0xe8

/*
 * The dirty ring (-[AppleParavirtDevice setupDirtyRing] and
 * addDirtyResource:command:arg0:arg1:): how the guest tells the host which
 * resources the CPU wrote.  Trap 0x101 (IOConnectTrap3) maps it into the
 * caller and copies out three pointers: _dirtyRO {u32 tail, u32 capacity},
 * read-only, the host's; _dirtyRW {u32 head}, the guest's; and _dirtyRing,
 * capacity entries of {u32 resource, u32 command, u64 arg0, u64 arg1}.
 * The guest writes entry head % capacity, then adds 1 to head; when
 * head - tail == capacity it calls trap 0x102 (IOConnectTrap0), and the
 * host must have room again when it returns, or the guest traps.  With no
 * host GPU yet, 0x102 consumes everything: tail = head.
 *
 * One object per connection: page 0 the RO part (mapped read-only), then
 * the RW head and, a cache line on, the ring.
 */
#define	PVGPU_T_DIRTY_SETUP	0x101
#define	PVGPU_T_DIRTY_DRAIN	0x102
#define	PVGPU_DIRTY_ENTRIES	1024
#define	PVGPU_DIRTY_ENTRY_SIZE	24
#define	PVGPU_DIRTY_RO_TAIL	0
#define	PVGPU_DIRTY_RO_CAP	4
#define	PVGPU_DIRTY_RW		PAGE_SIZE	/* head */
#define	PVGPU_DIRTY_RING	(PAGE_SIZE + 64)
#define	PVGPU_DIRTY_SIZE	(PAGE_SIZE + round_page(64 + \
				    PVGPU_DIRTY_ENTRIES * PVGPU_DIRTY_ENTRY_SIZE))

/*
 * IOGPU.framework's device methods (the same connection, IOGPUDevice's):
 *
 *   7	IOGPUCommandQueueCreate: struct in (1032 bytes of arguments), out
 *	{u64 queue ID, u64 global trace object ID}; a zero ID is fatal.
 *   16	IOGPUNotificationQueueCreate: scalars (entries, entry size: 256,
 *	40), out {u64 the queue's address in the caller, u32 its ID}; the
 *	caller then sets the connection's notification port with the ID
 *	as the reference, and IODataQueueDequeues completions from it.
 *	Each is 40 bytes: the user's completion block, two GPU times, a
 *	status, one more u64.
 *   28	the command queue's notification queue: scalars (queue ID,
 *	notification queue ID).
 *
 * The notification queue is an IODataQueue (IODataQueueShared.h):
 * {u32 queueSize, u32 head, u32 tail}, then queueSize bytes of entries
 * ({u32 size, data}), then the IODataQueueAppendix the kernel's
 * notifications use.  Nothing completes yet, so it stays empty.
 */
#define	PVGPU_UC_CREATE_CQ	7
#define	PVGPU_UC_CREATE_NQ	16
#define	PVGPU_UC_SET_CQ_NQ	28
#define	DQ_HEADER		12
#define	DQ_ENTRY_HEADER		4
#define	DQ_APPENDIX		(4 + 24)	/* version, mach_msg_header_t */
#define	DQ_MAX_SIZE		(1024 * 1024)

/*
 * Memory shared with the caller: OBJT_PHYS pages, also mapped in the
 * kernel.  The caller's mapping stays when the connection goes (as
 * IOSurface's) and holds its own object reference.
 */
struct pvgpu_shm {
	LIST_ENTRY(pvgpu_shm) link;
	vm_object_t	obj;
	char		*kva;
	vm_size_t	size;
	vm_offset_t	uaddr;		/* in the opener's map */
	uint32_t	id;
};

struct darwin_pvgpu_accel_conn {
	uint32_t	type;
	struct vmspace	*vm;		/* the opener's */
	struct sx	lock;
	struct pvgpu_shm *dirty;	/* trap 0x102 reads it unlocked */
	LIST_HEAD(, pvgpu_shm) nqs;	/* notification queues */
	uint32_t	next_id;	/* queue IDs */
};

static struct pvgpu_shm *
pvgpu_shm_alloc(vm_size_t size)
{
	struct pvgpu_shm *m;
	vm_page_t *ma;
	u_int i, n;

	size = round_page(size);
	n = atop(size);
	m = malloc(sizeof(*m), M_TEMP, M_WAITOK | M_ZERO);
	m->size = size;
	m->obj = vm_pager_allocate(OBJT_PHYS, 0, size, VM_PROT_DEFAULT, 0,
	    NULL);
	ma = malloc(n * sizeof(*ma), M_TEMP, M_WAITOK);
	VM_OBJECT_WLOCK(m->obj);
	for (i = 0; i < n; i++)
		ma[i] = vm_page_grab(m->obj, i, VM_ALLOC_ZERO);
	VM_OBJECT_WUNLOCK(m->obj);
	for (i = 0; i < n; i++) {
		vm_page_valid(ma[i]);
		vm_page_xunbusy(ma[i]);
	}
	m->kva = (char *)kva_alloc(size);
	pmap_qenter((vm_offset_t)m->kva, ma, n);
	free(ma, M_TEMP);
	return (m);
}

static void
pvgpu_shm_free(struct pvgpu_shm *m)
{

	pmap_qremove((vm_offset_t)m->kva, atop(m->size));
	kva_free((vm_offset_t)m->kva, m->size);
	vm_object_deallocate(m->obj);
	free(m, M_TEMP);
}

/* Map m into the opener (the caller): its first ro bytes read-only. */
static int
pvgpu_shm_map(struct darwin_pvgpu_accel_conn *ac, struct pvgpu_shm *m,
    vm_size_t ro)
{
	vm_map_t map = &ac->vm->vm_map;
	vm_offset_t addr = 0;
	int rv;

	if (curproc->p_vmspace != ac->vm)
		return (0xe00002c2);		/* kIOReturnBadArgument */
	vm_object_reference(m->obj);
	rv = vm_map_find(map, m->obj, 0, &addr, m->size, 0, VMFS_ANY_SPACE,
	    VM_PROT_READ | VM_PROT_WRITE, VM_PROT_READ | VM_PROT_WRITE, 0);
	if (rv != KERN_SUCCESS) {
		vm_object_deallocate(m->obj);
		return (0xe00002bd);		/* kIOReturnNoMemory */
	}
	if (ro != 0)
		(void)vm_map_protect(map, addr, addr + round_page(ro),
		    VM_PROT_READ, VM_PROT_READ, VM_MAP_PROTECT_SET_PROT |
		    VM_MAP_PROTECT_SET_MAXPROT);
	(void)vm_map_inherit(map, addr, addr + m->size, VM_INHERIT_NONE);
	m->uaddr = addr;
	return (0);
}

static int
darwin_pvgpu_accel_open(void *arg __unused, uint32_t type, struct proc *p,
    void **privp)
{
	struct darwin_pvgpu_accel_conn *ac;

	ac = malloc(sizeof(*ac), M_TEMP, M_WAITOK | M_ZERO);
	ac->type = type;
	ac->vm = p->p_vmspace;
	sx_init(&ac->lock, "darwin pvgpu conn");
	LIST_INIT(&ac->nqs);
	*privp = ac;
	return (0);
}

static void
darwin_pvgpu_accel_close(void *priv)
{
	struct darwin_pvgpu_accel_conn *ac = priv;
	struct pvgpu_shm *m;

	if (ac->dirty != NULL)
		pvgpu_shm_free(ac->dirty);
	while ((m = LIST_FIRST(&ac->nqs)) != NULL) {
		LIST_REMOVE(m, link);
		pvgpu_shm_free(m);
	}
	sx_destroy(&ac->lock);
	free(ac, M_TEMP);
}

static int
darwin_pvgpu_dirty_setup(struct darwin_pvgpu_accel_conn *ac,
    const uint64_t *args)
{
	struct pvgpu_shm *m;
	uint64_t out[3];
	int i, kr;

	sx_xlock(&ac->lock);
	if ((m = ac->dirty) == NULL) {
		m = pvgpu_shm_alloc(PVGPU_DIRTY_SIZE);
		*(volatile uint32_t *)(m->kva + PVGPU_DIRTY_RO_CAP) =
		    PVGPU_DIRTY_ENTRIES;
		if ((kr = pvgpu_shm_map(ac, m, PAGE_SIZE)) != 0) {
			sx_xunlock(&ac->lock);
			pvgpu_shm_free(m);
			return (kr);
		}
		atomic_store_rel_ptr((volatile uintptr_t *)&ac->dirty,
		    (uintptr_t)m);
	}
	sx_xunlock(&ac->lock);
	out[0] = m->uaddr;
	out[1] = m->uaddr + PVGPU_DIRTY_RW;
	out[2] = m->uaddr + PVGPU_DIRTY_RING;
	for (i = 0; i < 3; i++)
		if (copyout(&out[i], (void *)(uintptr_t)args[i],
		    sizeof(out[i])) != 0)
			return (0xe00002c2);	/* kIOReturnBadArgument */
	return (0);
}

static int
darwin_pvgpu_accel_trap(void *priv, uint32_t index, const uint64_t *args)
{
	struct darwin_pvgpu_accel_conn *ac = priv;
	struct pvgpu_shm *m;

	switch (index) {
	case PVGPU_T_DIRTY_SETUP:
		return (darwin_pvgpu_dirty_setup(ac, args));
	case PVGPU_T_DIRTY_DRAIN:
		m = (struct pvgpu_shm *)atomic_load_acq_ptr(
		    (volatile uintptr_t *)&ac->dirty);
		if (m == NULL)
			return (0xe00002cd);		/* kIOReturnNotOpen */
		atomic_store_rel_32((volatile uint32_t *)(m->kva +
		    PVGPU_DIRTY_RO_TAIL),
		    atomic_load_acq_32((volatile uint32_t *)(m->kva +
		    PVGPU_DIRTY_RW)));
		return (0);
	}
	printf("darwin: AppleParavirtDeviceUserClient: pid %d (%s) trap %#x "
	    "not implemented\n", curproc->p_pid, curproc->p_comm, index);
	return (0xe00002c7);			/* kIOReturnUnsupported */
}

/* Method 16: an IODataQueue of in[0] entries of in[1] bytes, mapped. */
static int
darwin_pvgpu_create_nq(struct darwin_pvgpu_accel_conn *ac,
    struct iokit_call *c)
{
	struct pvgpu_shm *m;
	uint64_t qsize;
	uint8_t *out;
	int kr;

	if (c->scalar_in_cnt < 2 || c->struct_out_size < 16)
		return (0xe00002c2);		/* kIOReturnBadArgument */
	qsize = c->scalar_in[0] * (c->scalar_in[1] + DQ_ENTRY_HEADER);
	if (c->scalar_in[0] == 0 || c->scalar_in[1] > DQ_MAX_SIZE ||
	    qsize > DQ_MAX_SIZE)
		return (0xe00002c2);
	m = pvgpu_shm_alloc(DQ_HEADER + qsize + DQ_APPENDIX);
	*(volatile uint32_t *)m->kva = (uint32_t)qsize;
	if ((kr = pvgpu_shm_map(ac, m, 0)) != 0) {
		pvgpu_shm_free(m);
		return (kr);
	}
	sx_xlock(&ac->lock);
	m->id = ++ac->next_id;
	LIST_INSERT_HEAD(&ac->nqs, m, link);
	sx_xunlock(&ac->lock);
	out = c->struct_out;
	memset(out, 0, 16);
	*(uint64_t *)out = m->uaddr;
	*(uint32_t *)(out + 8) = m->id;
	c->struct_out_size = 16;
	c->scalar_out_cnt = 0;
	return (0);
}

static int
darwin_pvgpu_accel_method(void *priv, struct iokit_call *c)
{
	struct darwin_pvgpu_accel_conn *ac = priv;
	uint8_t *out;
	uint32_t id;

	switch (c->selector) {
	case PVGPU_UC_CREATE_CQ:
		if (c->struct_out_size < 16)
			break;
		sx_xlock(&ac->lock);
		id = ++ac->next_id;
		sx_xunlock(&ac->lock);
		out = c->struct_out;
		*(uint64_t *)out = id;
		*(uint64_t *)(out + 8) = id;	/* the trace object ID */
		c->struct_out_size = 16;
		c->scalar_out_cnt = 0;
		return (0);
	case PVGPU_UC_CREATE_NQ:
		return (darwin_pvgpu_create_nq(ac, c));
	case PVGPU_UC_SET_CQ_NQ:
		if (c->scalar_in_cnt < 2)
			break;
		c->scalar_out_cnt = 0;
		c->struct_out_size = 0;
		return (0);
	case PVGPU_UC_DEVICE_INFO:
		if (c->struct_out_size < PVGPU_DEVINFO_SIZE +
		    PVGPU_FEATURES_SIZE)
			break;
		out = c->struct_out;
		memset(out, 0, c->struct_out_size);
		*(uint32_t *)(out + PVGPU_DEVINFO_SHADER_MAJOR) = 3;
		*(uint32_t *)(out + PVGPU_DEVINFO_SHADER_MINOR) = 2;
		out[PVGPU_DEVINFO_SIZE + 0] = 1;	/* features: valid */
		c->struct_out_size = PVGPU_DEVINFO_SIZE + PVGPU_FEATURES_SIZE;
		c->scalar_out_cnt = 0;
		return (0);
	}
	return (darwin_iokit_stub_method(&darwin_pvgpu_accel, ac->type, c));
}

static const struct iokit_uc_ops darwin_pvgpu_accel_ops = {
	.open = darwin_pvgpu_accel_open,
	.close = darwin_pvgpu_accel_close,
	.method = darwin_pvgpu_accel_method,
	.trap = darwin_pvgpu_accel_trap,
};

static const struct iokit_uc_ops darwin_pvgpu_fb_ops = {
	.open = darwin_pvgpu_fb_open,
	.close = darwin_pvgpu_fb_close,
	.method = darwin_pvgpu_fb_method,
};

static void
prop_cdata(struct iokit_object *e, const char *key, const char *s, size_t len)
{

	iokit_entry_set_property(e, key, iokit_value_data(s, len));
}

/* NUL-terminated string data, as the device tree's string properties */
#define	PROP_CDATA(e, key, lit)	prop_cdata(e, key, lit, sizeof(lit))

void
darwin_pvgpu_init(struct iokit_object *pe)
{
	struct iokit_object *armio, *dev, *gpu, *fb;

	armio = iokit_entry_create(ENTRY_CLASSES("AppleARMIO"), "arm-io");
	PROP_CDATA(armio, "name", "arm-io");
	PROP_CDATA(armio, "device_type", "vma2-io");
	PROP_CDATA(armio, "compatible", "arm-io,vma2");
	iokit_entry_attach(armio, pe, IOKIT_PLANE_SERVICE);
	iokit_entry_attach(armio, pe, IOKIT_PLANE_DEVICETREE);

	dev = iokit_entry_create(ENTRY_CLASSES("AppleARMIODevice"), "gpu");
	PROP_CDATA(dev, "name", "gpu");
	PROP_CDATA(dev, "compatible", "paravirtualizedgraphics,gpu");
	PROP_CDATA(dev, "device_type", "paravirtualizedgraphics");
	iokit_entry_attach(dev, armio, IOKIT_PLANE_SERVICE);
	iokit_entry_attach(dev, armio, IOKIT_PLANE_DEVICETREE);

	gpu = iokit_entry_create(ENTRY_CLASSES("AppleParavirtGPU\0"
	    "IOGPU\0IOAccelerator"), "AppleParavirtGPU");
	iokit_entry_set_property(gpu, "IOClass",
	    iokit_value_string("AppleParavirtGPU"));
	iokit_entry_set_property(gpu, "IOMatchCategory",
	    iokit_value_string("IOAccelerator"));
	iokit_entry_set_property(gpu, "IOProviderClass",
	    iokit_value_string("AppleARMIODevice"));
	iokit_entry_set_property(gpu, "IONameMatched",
	    iokit_value_string("paravirtualizedgraphics,gpu"));
	iokit_entry_set_property(gpu, "CFBundleIdentifier",
	    iokit_value_string("com.apple.driver.AppleParavirtGPUIOGPUFamily"));
	iokit_entry_set_property(gpu, "MetalPluginName",
	    iokit_value_string("AppleParavirtGPUMetalIOGPUFamily"));
	iokit_entry_set_property(gpu, "MetalPluginClassName",
	    iokit_value_string("AppleParavirtDevice"));
	iokit_entry_set_property(gpu, "DisplayPortCount",
	    iokit_value_number(1, 32));
	iokit_entry_set_userclient(gpu, darwin_pvgpu_accel.cls,
	    &darwin_pvgpu_accel_ops, NULL);
	iokit_entry_attach(gpu, dev, IOKIT_PLANE_SERVICE);

	fb = iokit_entry_create(ENTRY_CLASSES("AppleParavirtFramebuffer\0"
	    "IOMobileFramebuffer"), "AppleParavirtFramebuffer");
	iokit_entry_set_property(fb, "external", iokit_value_bool(false));
	/* 0: named "primary", which QuartzCore's display 0 has to be */
	iokit_entry_set_property(fb, "primary", iokit_value_number(0, 32));
	darwin_pvgpu_modes(fb);
	darwin_pvgpu_surface = darwin_iosurface_create_kernel(PVGPU_WIDTH,
	    PVGPU_HEIGHT, 4, PVGPU_FORMAT);
	iokit_entry_set_userclient(fb, darwin_pvgpu_fb.cls,
	    &darwin_pvgpu_fb_ops, NULL);
	iokit_entry_attach(fb, gpu, IOKIT_PLANE_SERVICE);
}

/* After iokit_registry_reset: the framebuffer's surface goes. */
void
darwin_pvgpu_fini(void)
{

	if (darwin_pvgpu_surface != NULL) {
		darwin_iosurface_release(darwin_pvgpu_surface);
		darwin_pvgpu_surface = NULL;
	}
}
