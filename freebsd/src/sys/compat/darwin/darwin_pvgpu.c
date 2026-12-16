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
 * the display's size, BGRA, which IOMFB then looks up with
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
 * device info (265), the dirty ring's traps (0x101, 0x102), and IOGPU's
 * trace ID groups (6), command and notification queues (7, 16, 28),
 * resources (9) and device shmem (14, 15); the framebuffer's, the
 * methods above.  Every other call goes to darwin_iokit.c's stub: it
 * succeeds with nothing in it and is logged once, to learn what's needed.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/lock.h>
#include <sys/jail.h>
#include <sys/kernel.h>
#include <sys/malloc.h>
#include <sys/mutex.h>
#include <sys/proc.h>
#include <sys/rwlock.h>
#include <sys/sx.h>
#include <sys/taskqueue.h>

#include <vm/vm.h>
#include <vm/vm_param.h>
#include <vm/pmap.h>
#include <vm/vm_extern.h>
#include <vm/vm_map.h>
#include <vm/vm_object.h>
#include <vm/vm_page.h>
#include <vm/vm_pageout.h>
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
 * WindowServer draws on it at two pixels a point, so 2880x1800 is a
 * 1440x900 desktop (a MacBook Air's); on 1920x1080 it had 960x540 points
 * and the first-boot panels did not fit.
 */
#define	PVGPU_WIDTH	2880
#define	PVGPU_HEIGHT	1800
#define	PVGPU_FORMAT	0x42475241	/* 'BGRA' */

/* IOMobileFramebufferUserClient's methods (IOMobileFramebuffer.framework) */
#define	IOMFB_M_SWAP_BEGIN	4	/* -> the swap's ID */
#define	IOMFB_M_SWAP_END	5	/* the swap record (1760 bytes; below) */
#define	IOMFB_M_SWAP_WAIT	6	/* ID, ... */
#define	IOMFB_M_DISPLAY_SIZE	8	/* -> width, height */
#define	IOMFB_M_DIGITAL_OUT_STATE 25	/* -> state; 0 is off */
#define	IOMFB_M_ENABLE_NOTIFY	72	/* callout, refcon, type, 0 */
#define	IOMFB_M_FRAME_INFO_NAME	74	/* index -> count, mode; the name */
#define	IOMFB_M_GET_BLOCK	79	/* type, ... -> the block */
#define	IOMFB_M_LAYER_SURFACE	83	/* layer -> a port to its surface */

/*
 * Notifications (IOMobileFramebufferEnable*Notifications): method 72 with
 * {the type's handler in IOMobileFramebuffer (a callout), the framebuffer
 * object (its refcon), type, 0}; all zero but the type disables it.  Each
 * comes as an IOKit async completion (iokit_port_async_result) to the
 * port the client set for its type, with the callout and refcon in the
 * reference.  Type 5 is the vsync (IOMobileFramebufferEnableVSync-
 * Notifications): six args, three u64 as 32-bit halves: the vblank's
 * count, its time (mach_continuous_time, which the handler converts to
 * mach_absolute_time; CNTVCT here, the same), and one more (0); the
 * handler calls the client's (fb, count, time, that, refcon).
 * Type 7 is a swap's completion (WindowServer's, set up without an
 * exported Enable*): five args, the swap's ID and two u64 as 32-bit halves
 * (the time it went on glass here, and 0); the handler calls (fb, ID,
 * time, that, refcon).  WindowServer swaps (SwapBegin, SwapEnd, SwapWait:
 * methods 4, 5, 6) and waits for that before its next; the stub gave every
 * swap ID 0 and completed none, and it presented once.  Here a swap ends
 * on the next vblank (60 Hz), which also sends the vsyncs.
 * Types 1 (power) and 9 (DCP reset) never fire.
 *
 * Type 3 is frame info, a swap's presentation feedback, and it is what
 * QuartzCore keeps its display timing by (CADisplayLink, the Language
 * Chooser's animation): it asks IOMobileFramebufferSupportedFrameInfo for
 * the display's frame-info names (method 74, index i -> {count, mode} and
 * the name, 64 bytes; mode 1 would mean a shared data queue) and sets up
 * none of it when there are none -- the stub's zeros.  Its callback reads
 * Presentation_time (else Vbl_FrameTime) and Requested_presentation.  A
 * notification's args: a mask of the names present (bit i: name i; bit 31:
 * each value is a u64 in two 32-bit halves, low first), the swap's ID,
 * then the values.  Sent with each swap's completion.
 */
#define	IOMFB_NOTIFY_TYPES	16
#define	IOMFB_NOTIFY_FRAME_INFO	3
#define	IOMFB_NOTIFY_VSYNC	5
#define	IOMFB_NOTIFY_SWAP_DONE	7
#define	IOMFB_FRAME_INFO_NAME_SIZE 64
static const char *const pvgpu_frame_info_names[] = {
	"Presentation_time", "Vbl_FrameTime", "Requested_presentation",
};
#define	PVGPU_FRAME_INFO_NAMES	nitems(pvgpu_frame_info_names)
#define	PVGPU_VSYNC_HZ		60
#define	PVGPU_SWAPS_PENDING	8

/*
 * SwapEnd's record (WindowServer's, read in a run), from the swap's ID on
 * as Asahi's DCP driver has the swap (struct dcp_swap) after its swap_id:
 *	0x98	u32 the swap's ID (SwapBegin's)
 *	0x9c	u32 each layer's IOSurface ID [4] (0: none)
 *	0xac	the source rectangles [4], {u32 x, y, w, h}
 *	0xec	u32 the layers' flags [4]
 *	0xfc	u32 [4], not known
 *	0x10c	the destination rectangles [4], {u32 x, y, w, h}
 *	0x14c	u32 the layers the swap sets (bit per layer)
 * WindowServer's layer 0 is the display (its size, two IOSurfaces taken
 * in turn), layer 1 the pointer (128x128 at its place).  The host gets
 * 0x98..0x150 as message PVGPU_HOST_SWAP, to show the layers.
 */
#define	IOMFB_SWAP_FIRST	0x98
#define	IOMFB_SWAP_END		0x150

static void pvgpu_host_swap(const uint8_t *rec, uint32_t len);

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
	LIST_ENTRY(darwin_pvgpu_conn) link;
	uint32_t	type;
	/* under pvgpu_fb_sx: per notification type, its port and callout */
	void		*ports[IOMFB_NOTIFY_TYPES];
	uint64_t	callout[IOMFB_NOTIFY_TYPES], refcon[IOMFB_NOTIFY_TYPES];
	uint64_t	vsync_count;
	uint32_t	swap_next;		/* the last ID SwapBegin gave */
	uint32_t	swaps[PVGPU_SWAPS_PENDING];	/* ended, not done */
	u_int		nswaps;
};

static LIST_HEAD(, darwin_pvgpu_conn) pvgpu_fbs = LIST_HEAD_INITIALIZER(pvgpu_fbs);
static struct sx pvgpu_fb_sx;
static struct timeout_task pvgpu_vsync_task;
static bool pvgpu_vsync_armed, pvgpu_vsync_stop;	/* under pvgpu_fb_sx */

/* Whether pc would send anything on a vblank; pvgpu_fb_sx held. */
static bool
pvgpu_fb_wants_vblank(struct darwin_pvgpu_conn *pc)
{

	return ((pc->callout[IOMFB_NOTIFY_VSYNC] != 0 &&
	    pc->ports[IOMFB_NOTIFY_VSYNC] != NULL) || pc->nswaps != 0);
}

/* Arms the next vblank if a framebuffer wants it; pvgpu_fb_sx held. */
static void
pvgpu_vsync_arm(void)
{
	struct darwin_pvgpu_conn *pc;

	if (pvgpu_vsync_armed || pvgpu_vsync_stop)
		return;
	LIST_FOREACH(pc, &pvgpu_fbs, link)
		if (pvgpu_fb_wants_vblank(pc))
			break;
	if (pc == NULL)
		return;
	pvgpu_vsync_armed = true;
	taskqueue_enqueue_timeout_sbt(taskqueue_thread, &pvgpu_vsync_task,
	    SBT_1S / PVGPU_VSYNC_HZ, 0, C_PREL(1));
}

/* One notification of TYPE to pc, if its client enabled it and set a port */
static void
pvgpu_fb_notify(struct darwin_pvgpu_conn *pc, u_int type,
    const uint64_t *args, u_int nargs)
{
	uint64_t ref[8];

	if (pc->callout[type] == 0 || pc->ports[type] == NULL)
		return;
	memset(ref, 0, sizeof(ref));
	ref[1] = pc->callout[type];
	ref[2] = pc->refcon[type];
	(void)iokit_port_async_result(pc->ports[type], ref, 0, args, nargs);
}

/* A vblank: the swaps ended since the last complete, then the vsyncs. */
static void
pvgpu_vsync(void *arg __unused, int pending __unused)
{
	struct darwin_pvgpu_conn *pc;
	uint64_t args[2 + 2 * PVGPU_FRAME_INFO_NAMES], now;
	u_int i, k;

	__asm __volatile("isb; mrs %0, cntvct_el0" : "=r" (now));
	sx_xlock(&pvgpu_fb_sx);
	pvgpu_vsync_armed = false;
	LIST_FOREACH(pc, &pvgpu_fbs, link) {
		for (i = 0; i < pc->nswaps; i++) {
			/* frame info: every name, each the vblank's time */
			args[0] = 0x80000000u | ((1u << PVGPU_FRAME_INFO_NAMES) - 1);
			args[1] = pc->swaps[i];
			for (k = 0; k < PVGPU_FRAME_INFO_NAMES; k++) {
				args[2 + 2 * k] = (uint32_t)now;
				args[3 + 2 * k] = (uint32_t)(now >> 32);
			}
			pvgpu_fb_notify(pc, IOMFB_NOTIFY_FRAME_INFO, args,
			    2 + 2 * PVGPU_FRAME_INFO_NAMES);
			args[0] = pc->swaps[i];
			args[1] = (uint32_t)now;
			args[2] = (uint32_t)(now >> 32);
			args[3] = 0;
			args[4] = 0;
			pvgpu_fb_notify(pc, IOMFB_NOTIFY_SWAP_DONE, args, 5);
		}
		pc->nswaps = 0;
		pc->vsync_count++;
		args[0] = (uint32_t)pc->vsync_count;
		args[1] = (uint32_t)(pc->vsync_count >> 32);
		args[2] = (uint32_t)now;
		args[3] = (uint32_t)(now >> 32);
		args[4] = 0;
		args[5] = 0;
		pvgpu_fb_notify(pc, IOMFB_NOTIFY_VSYNC, args, 6);
	}
	pvgpu_vsync_arm();
	sx_xunlock(&pvgpu_fb_sx);
}

static int
darwin_pvgpu_fb_open(void *arg __unused, uint32_t type,
    struct proc *p __unused, void **privp)
{
	struct darwin_pvgpu_conn *pc;

	pc = malloc(sizeof(*pc), M_TEMP, M_WAITOK | M_ZERO);
	pc->type = type;
	sx_xlock(&pvgpu_fb_sx);
	LIST_INSERT_HEAD(&pvgpu_fbs, pc, link);
	sx_xunlock(&pvgpu_fb_sx);
	*privp = pc;
	return (0);
}

static void
darwin_pvgpu_fb_close(void *priv)
{
	struct darwin_pvgpu_conn *pc = priv;
	u_int i;

	sx_xlock(&pvgpu_fb_sx);
	LIST_REMOVE(pc, link);
	sx_xunlock(&pvgpu_fb_sx);
	for (i = 0; i < IOMFB_NOTIFY_TYPES; i++)
		iokit_port_release(pc->ports[i]);
	free(pc, M_TEMP);
}

/* IOConnectSetNotificationPort: the port for one notification type */
static void
darwin_pvgpu_fb_notify_port(void *priv, uint32_t type, void *port,
    uint64_t reference __unused)
{
	struct darwin_pvgpu_conn *pc = priv;
	void *old = port;

	darwin_log("darwin: IOMobileFramebuffer: pid %d: notification port, type "
	    "%u\n", curproc->p_pid, type);
	sx_xlock(&pvgpu_fb_sx);
	if (type < IOMFB_NOTIFY_TYPES) {
		old = pc->ports[type];
		pc->ports[type] = port;
		pvgpu_vsync_arm();
	}
	sx_xunlock(&pvgpu_fb_sx);
	iokit_port_release(old);	/* the old one, or an unknown type's */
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
	case IOMFB_M_ENABLE_NOTIFY:
		if (c->scalar_in_cnt < 3 ||
		    c->scalar_in[2] >= IOMFB_NOTIFY_TYPES)
			break;
		sx_xlock(&pvgpu_fb_sx);
		pc->callout[c->scalar_in[2]] = c->scalar_in[0];
		pc->refcon[c->scalar_in[2]] = c->scalar_in[1];
		pvgpu_vsync_arm();
		sx_xunlock(&pvgpu_fb_sx);
		c->scalar_out_cnt = 0;
		c->struct_out_size = 0;
		return (0);
	case IOMFB_M_FRAME_INFO_NAME:
		if (c->scalar_in_cnt < 1 || c->scalar_out_cnt < 2 ||
		    c->struct_out_size < IOMFB_FRAME_INFO_NAME_SIZE)
			break;
		if (c->scalar_in[0] >= PVGPU_FRAME_INFO_NAMES)
			return (0xe00002c2);		/* kIOReturnBadArgument */
		c->scalar_out[0] = PVGPU_FRAME_INFO_NAMES;
		c->scalar_out[1] = 0;		/* by message, not a data queue */
		c->scalar_out_cnt = 2;
		memset(c->struct_out, 0, IOMFB_FRAME_INFO_NAME_SIZE);
		strlcpy(c->struct_out, pvgpu_frame_info_names[c->scalar_in[0]],
		    IOMFB_FRAME_INFO_NAME_SIZE);
		c->struct_out_size = IOMFB_FRAME_INFO_NAME_SIZE;
		return (0);
	case IOMFB_M_SWAP_BEGIN:
		if (c->scalar_out_cnt < 1)
			break;
		sx_xlock(&pvgpu_fb_sx);
		if (++pc->swap_next == 0)
			pc->swap_next = 1;
		c->scalar_out[0] = pc->swap_next;
		sx_xunlock(&pvgpu_fb_sx);
		c->scalar_out_cnt = 1;
		c->struct_out_size = 0;
		return (0);
	case IOMFB_M_SWAP_END:
		/* to the host, to show; done on the next vblank (pvgpu_vsync) */
		if (c->struct_in_size >= IOMFB_SWAP_END)
			pvgpu_host_swap((const uint8_t *)c->struct_in +
			    IOMFB_SWAP_FIRST, IOMFB_SWAP_END - IOMFB_SWAP_FIRST);
		sx_xlock(&pvgpu_fb_sx);
		if (pc->nswaps < PVGPU_SWAPS_PENDING)
			pc->swaps[pc->nswaps++] = pc->swap_next;
		pvgpu_vsync_arm();
		sx_xunlock(&pvgpu_fb_sx);
		c->scalar_out_cnt = 0;
		c->struct_out_size = 0;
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
 * ColorElements) and QuartzCore parses them: the display's size at
 * 60 Hz (reduced blanking), the preferred one, and 1280x720 (CEA-861's
 * timing; rates 16.16), with one color mode, 8-bit RGB, SDR.
 */
/* A TimingElements entry: one timing at 60 Hz, color mode 1. */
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
	    PVGPU_WIDTH, 48, 32, 80, PVGPU_HEIGHT, 3, 6, 43,
	    (PVGPU_WIDTH + 48 + 32 + 80) * (PVGPU_HEIGHT + 3 + 6 + 43) * 60,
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
 * The plugin copies the device info as it comes: an undefined value is
 * read as 0 (supportsSampleCount: is n <= MSAASamples, so with 0 no
 * render pipeline could be built: "rasterSampleCount (1) is not
 * supported by device").  Defined here: the basic limits, as an Apple
 * GPU has them (pvgpu_devinfo[]), the shader version (3.2) and the
 * features' valid bit.  The optional features stay off.  With a host GPU
 * these will come from the host.  Every other method is the stub's.
 */
#define	PVGPU_DEVINFO_DEFINED	180	/* 45 "Defined" bytes, one a value */

static const struct {
	int	index;		/* of the 45 values */
	uint32_t value;
} pvgpu_devinfo[] = {
	{ 0, 4 },		/* MSAASamples: 1, 2 and 4 */
	{ 1, 0 },		/* D24S8Supported: no, as Apple GPUs */
	{ 2, 1024 },		/* MaxThreadsPerThreadgroupW */
	{ 3, 1024 },		/* MaxThreadsPerThreadgroupH */
	{ 4, 1024 },		/* MaxThreadsPerThreadgroupD */
	{ 5, 32768 },		/* MaxThreadgroupMemoryLength */
	/*
	 * IsFramebufferReadSupported: without it CoreAnimation still builds
	 * its backdrop shaders (BvcmA2Xh, TimgBvcmA2Xh_Isup: a color matrix
	 * on what the target holds), but with nothing to read: the functions
	 * came out as "return NaN", and the Language Chooser's glass panel
	 * was a black rectangle.
	 */
	{ 6, 1 },		/* IsFramebufferReadSupported */
	{ 8, 1 },		/* SupportsNativeHardwareFP16 */
	{ 12, 16 },		/* LinearTextureAlignment */
	{ 13, 1 },		/* HeapBuffers */
	{ 15, 1 },		/* HeapTextures */
	{ 28, 1024 },		/* MaxTotalComputeThreadsPerThreadgroup */
	{ 30, 32768 },		/* MaxComputeThreadgroupMemory */
	{ 31, 16 },		/* MaxComputeThreadgroupMemoryAlignmentBytes */
	{ 32, 0x10 },		/* SupportFlags2024: SupportsSharedMemoryHeap */
	{ 33, 8 },		/* GpuCoreCount */
	{ 34, 2048 },		/* MaxTextureLayers */
	{ 38, 16 },		/* ArgumentBuffersMaxSamplerCount */
	{ 39, 16 },		/* MinimumLinearTextureAlignment */
};
#define	PVGPU_UC_DEVICE_INFO	265
#define	PVGPU_DEVINFO_SIZE	236
#define	PVGPU_FEATURES_SIZE	56
#define	PVGPU_FEAT_TEXDESC2	0x32	/* supportsTextureDescriptor2 */
#define	PVGPU_FEAT_SWIZZLE	0x1e	/* supportsSwizzledTextures */
#define	PVGPU_FEAT_HEAPS	0x9	/* metalHeaps */
#define	PVGPU_FEAT_SHARED_HEAPS	0x25	/* supportsSharedStorageHeaps */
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
/*
 * Method 0 (IOGPUDeviceCreateWithOptions, right after opening): struct out,
 * 64 bytes, kept at IOGPUDevice + 160: u32 config at 0 and 4, u64 at 8 and
 * 16, u32 at 24 (IOGPUDeviceGetConfig64), u64 the shared memory size at 32
 * (IOGPUDeviceGetSharedMemorySize), u64 the largest resource at 40
 * (IOGPUDeviceGetMaxResourceSize).  -[IOGPUMetalDevice
 * recommendedMaxWorkingSetSize] is the u64 at 16, or when 0 the shared
 * memory size; maxBufferLength is the largest resource.  The stub's zeros
 * made both 0, and CoreImage refused every tile of the Language Chooser's
 * background ("memory requirement of 768 too big").  Given as an
 * Apple-silicon Mac gives them for its memory: working set 3/4 of it, the
 * largest buffer half.  The config words stay 0.
 */
#define	PVGPU_UC_DEVICE_CONFIG	0
#define	PVGPU_CONFIG_SIZE	64
#define	PVGPU_CONFIG_WORKING_SET 16
#define	PVGPU_CONFIG_SHARED_MEM	32
#define	PVGPU_CONFIG_MAX_RESOURCE 40

/*
 * Method 6 (IOGPUDeviceRef.c's getNextGIDGroup): struct out {u64 min, u64
 * max}, the next group of global trace IDs, which the client hands out
 * from min until it reaches max; min must not be 0.  Groups are
 * device-wide, as the IDs are.
 */
#define	PVGPU_UC_GID_GROUP	6
#define	PVGPU_GID_GROUP_SIZE	4096
static uint64_t darwin_pvgpu_next_gid = PVGPU_GID_GROUP_SIZE;

#define	PVGPU_UC_CREATE_CQ	7
#define	PVGPU_UC_CREATE_RESOURCE 9
#define	PVGPU_UC_CREATE_NQ	16
#define	PVGPU_UC_SET_CQ_NQ	28

/*
 * Methods 14 and 15, IOGPUDeviceCreateDeviceShmem and Destroy: memory the
 * client writes command buffers into (IOGPUMetalDeviceShmemPool, 16 KB
 * at a time).  14: scalars (size, kind), struct out {u64 its address in
 * the caller, u32 size, u32 ID}; 15: scalar (ID).  Kept mapped in the
 * kernel too, for the host side to read submissions from.
 */
#define	PVGPU_UC_CREATE_SHMEM	14
#define	PVGPU_UC_DESTROY_SHMEM	15
#define	PVGPU_SHMEM_MAX		(64 * 1024 * 1024)

/*
 * Method 9, IOGPUResourceCreate: struct in (160 bytes here), struct out of
 * 88 bytes plus the device's client-shared private size, which
 * IOGPUResource keeps as:
 *
 *   0	u64 GPU virtual address		8   u64 CPU address (data bytes)
 *   16	u64 client shared (not NULL, or IOGPU's init fails)
 *   24	u64 metadata bytes (type 0x40)	32  u32 flags (1: zero the data)
 *   36	u32 the resource's ID		40  u64 resident size
 *   48	u64 global trace object ID	56  16 bytes; 72 u64 protection
 *   80	u64 GPU virtual address length	88  client shared private bytes
 *
 * The arguments: 0 u32 type (low nibble 0: a buffer; 0x82: a texture on
 * an IOSurface, whose ID is at 0x38), 20 u32 flags, 72 u64 the data size.
 * A resource with a size gets memory in 16K blocks (darwin_gpu_pages, for
 * the host's GPU to use in place), mapped in the caller, whose address is
 * its GPU address too; others get a GPU address of their own.
 * Every one gets 256 bytes of client shared memory, zeroed.  Nothing is
 * freed until the caller exits (the release method isn't known yet).
 */
#define	RES_ARG_TYPE		0
#define	RES_ARG_CLIENT		56	/* u64: the client's memory (0x80) */
#define	RES_ARG_SIZE		72
#define	RES_TYPE_CLIENT		0x80
#define	RES_OUT_GPU_VA		0
#define	RES_OUT_CPU		8
#define	RES_OUT_SHARED		16
#define	RES_OUT_ID		36
#define	RES_OUT_RESIDENT	40
#define	RES_OUT_TRACE_ID	48
#define	RES_OUT_GPU_VA_LEN	80
#define	RES_OUT_MIN		88
#define	RES_SHARED_SLOT		256
#define	RES_SHARED_REGION	(16 * 1024 * 1024)
#define	RES_MAX_SIZE		(1ULL << 32)
#define	RES_GPU_VA_BASE		(1ULL << 40)	/* for resources without memory */
#define	RES_GPU_VA_STRIDE	(64 * 1024 * 1024)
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
	bool		dataqueue;	/* a notification queue (16) */
	void		*port;		/* its notification port, a send right */
};

/*
 * A resource with memory (method 9): its object, which the caller maps
 * and the host may too (method 3), by the resource's ID.
 */
struct pvgpu_res {
	LIST_ENTRY(pvgpu_res) link;
	uint32_t	id;
	uint32_t	type;
	vm_object_t	obj;
	vm_size_t	size;
	vm_offset_t	uaddr;		/* its mapping in the opener */
	bool		client;		/* on the client's own range (0x80) */
	bool		dying;		/* deleted; until the host is done */
};

/* A command queue (7) and its notification queue (28), by ID. */
struct pvgpu_cq {
	LIST_ENTRY(pvgpu_cq) link;
	uint32_t	id;
	uint32_t	nq;
};

struct darwin_pvgpu_accel_conn {
	LIST_ENTRY(darwin_pvgpu_accel_conn) link;	/* pvgpu_guests */
	uint32_t	gid;		/* its ID for the host */
	pid_t		pid;
	uint32_t	type;
	struct vmspace	*vm;		/* the opener's */
	struct sx	lock;
	struct pvgpu_shm *dirty;	/* trap 0x102 reads it unlocked */
	LIST_HEAD(, pvgpu_shm) shms;	/* notification queues, shmems */
	LIST_HEAD(, pvgpu_cq) cqs;	/* command queues */
	LIST_HEAD(, pvgpu_res) res;	/* resources with memory */
	uint32_t	next_id;	/* queue IDs */
	uint32_t	submits;	/* trap 0's count, its answer */
	uint32_t	next_res;	/* resource IDs */
	uint64_t	next_gpu_va;	/* for resources without memory */
	vm_offset_t	shared;		/* the client shared region in use */
	vm_size_t	shared_used;
};

/*
 * The host side: AppleParavirtGPUHost, a service under AppleParavirtGPU
 * whose user client (one at a time, unjailed root only) is the helper
 * that runs the guests' GPU work, on the Darling side.  Its methods:
 *
 *   0	wait: scalar (timeout, ms, at most 1000); struct out (at most
 *	4096 bytes) {u64 sequence, u32 guest, u32 its pid, u32 kind, u32 a,
 *	u32 b, u32 payload size, payload}; kIOReturnTimeout when none came.
 *	Kind 1, a submission: a queue, b its notification queue, the
 *	submit's arguments; it waits for method 1.  Kind 2, one of the
 *	driver's object methods (0x100-0x10d: textures, states, pipelines,
 *	functions made and released; their struct input is the serialized
 *	operation): a the selector, the struct input (at most 4064 bytes);
 *	or method 9, a resource made (buffers, IOSurface textures, whose
 *	input ends with the driver's operation): a 9, {u32 its ID, u32
 *	type, u64 GPU address} and then the input; or a 0x1001, a resource
 *	deleted (trap 1): {u32 its ID}, nq 1.
 *	The guest had its answer (success, 0) already; nothing to complete,
 *	but a message with nq 1: a method its caller waits for, or a
 *	deletion, whose resource stays selectable (3) until then.
 *	Both come in the order the guests made them.
 *   1	complete: scalars (sequence, status): the guest's blocks are
 *	posted with that status now.
 *   2	select: scalars (guest, shared memory ID); scalar out its size:
 *	what IOConnectMapMemory (type 0) maps next, read-write.
 *   3	select a resource: scalars (guest, resource ID, from method 9),
 *	the same way.  The PG command stream is in the guests' buffers:
 *	the kernel command buffer (device shmem) holds "exec" commands
 *	{u32 0x10000, u32 size, u32 count, then {u32 resource ID, u32
 *	length} each} naming them.
 *   4	select an IOSurface: scalar (its ID, at 0x38 of a type 0x82
 *	resource's input); scalars out {data size, width, height, bytes per
 *	row, pixel format}; mapped the same way.  The host draws into it.
 *
 * While a host is attached, trap 0 queues the submission for it instead
 * of completing it; when the host goes, what it hadn't completed is
 * completed (status 0), so no guest waits forever.  Without a host,
 * submissions complete at once.
 */
struct pvgpu_submission {
	TAILQ_ENTRY(pvgpu_submission) link;
	uint64_t	seq;
	uint32_t	gid;
	pid_t		pid;
	uint32_t	kind;		/* PVGPU_MSG_* */
	uint32_t	queue;		/* submit: queue; method: selector */
	uint32_t	nq;		/* submit: its notification queue */
	uint32_t	argsize;
	uint64_t	blocks[2];
	uint8_t		*args;		/* argsize bytes, M_TEMP */
	/*
	 * A method whose caller waits for the host (pvgpu_method_waits):
	 * the caller owns it and frees it; the host's complete only marks it
	 * answered.  PVGPU_W_* says where it is, under pvgpu_host_mtx.
	 */
	int		wait;
};
#define	PVGPU_W_NONE		0	/* not waited for */
#define	PVGPU_W_PENDING		1	/* queued for the host */
#define	PVGPU_W_TAKEN		2	/* the host has it (pvgpu_inflight) */
#define	PVGPU_W_ANSWERED	3	/* completed, or the host went */

/* what a host message is: a submission (to complete) or a method's input */
#define	PVGPU_MSG_SUBMIT	1
#define	PVGPU_MSG_METHOD	2
/* a pseudo-selector: a resource deleted (trap 1), {u32 its ID} */
#define	PVGPU_HOST_RES_DELETED	0x1001
#define	PVGPU_MSG_IS_RES_DELETED(s) ((s)->kind == PVGPU_MSG_METHOD && \
				    (s)->queue == PVGPU_HOST_RES_DELETED)
/* a pseudo-selector: the guest closed its device (no payload, no answer) */
#define	PVGPU_HOST_GUEST_GONE	0x1002
/*
 * a pseudo-selector: a display swap (IOMFB SwapEnd's layers, see
 * IOMFB_SWAP_FIRST; guest 0, no answer), after the submissions before it
 */
#define	PVGPU_HOST_SWAP		0x1003
#define	PVGPU_HOST_HEADER	32
#define	PVGPU_HOST_PAYLOAD_MAX	(4096 - PVGPU_HOST_HEADER)
TAILQ_HEAD(pvgpu_submissions, pvgpu_submission);

static void
pvgpu_msg_free(struct pvgpu_submission *s)
{

	free(s->args, M_TEMP);
	free(s, M_TEMP);
}

#define	PVGPU_HOST_WAIT		0
#define	PVGPU_HOST_COMPLETE	1
#define	PVGPU_HOST_SELECT	2
#define	PVGPU_HOST_SELECT_RES	3
#define	PVGPU_HOST_SELECT_SURFACE 4
#define	PVGPU_HOST_INPUT	5
#define	PVGPU_HOST_WAIT_MAX	1000	/* ms */

/* PVGPU_HOST_INPUT's kinds (scalar 0); darwin_hidevent.c's events */
#define	PVGPU_INPUT_POINTER	1	/* x, y (IOFixed, 0..1), buttons */
#define	PVGPU_INPUT_SCROLL	2	/* dx, dy (IOFixed; y up) */
#define	PVGPU_INPUT_KEY		3	/* usage page, usage, down */

static struct sx pvgpu_sx;		/* the guest list; before ac->lock */
static LIST_HEAD(, darwin_pvgpu_accel_conn) pvgpu_guests =
    LIST_HEAD_INITIALIZER(pvgpu_guests);
static uint32_t pvgpu_next_gid;
static struct mtx pvgpu_host_mtx;	/* the rest; a leaf */
static bool pvgpu_host_attached;
static uint64_t pvgpu_host_seq;
static struct pvgpu_submissions pvgpu_pending =
    TAILQ_HEAD_INITIALIZER(pvgpu_pending);	/* not taken by the host */
static struct pvgpu_submissions pvgpu_inflight =
    TAILQ_HEAD_INITIALIZER(pvgpu_inflight);	/* taken, not completed */

static int pvgpu_dq_enqueue(struct pvgpu_shm *m, const void *data,
    uint32_t len, bool *wakep);

/*
 * The scheduled and completed blocks (0: none) to ac's notification
 * queue nq, with status, as IOGPU's 40-byte completions {block, GPU
 * start, GPU end (mach_absolute_time), u32 status, u64 0}; its port is
 * woken when the reader may be waiting.  ac->lock held.
 */
static int
pvgpu_post(struct darwin_pvgpu_accel_conn *ac, uint32_t nq,
    const uint64_t blocks[2], uint32_t status)
{
	uint8_t ent[40];
	struct pvgpu_shm *m;
	uint64_t now;
	bool wake = false, w;
	int i, error = 0;

	sx_assert(&ac->lock, SA_XLOCKED);
	LIST_FOREACH(m, &ac->shms, link)
		if (m->dataqueue && m->id == nq)
			break;
	if (m == NULL)
		return (ENOENT);
	__asm __volatile("isb; mrs %0, cntvct_el0" : "=r" (now));
	for (i = 0; i < 2 && error == 0; i++) {
		if (blocks[i] == 0)
			continue;
		memset(ent, 0, sizeof(ent));
		*(uint64_t *)ent = blocks[i];
		*(uint64_t *)(ent + 8) = now;
		*(uint64_t *)(ent + 16) = now;
		*(uint32_t *)(ent + 24) = status;
		w = false;
		error = pvgpu_dq_enqueue(m, ent, sizeof(ent), &w);
		wake |= w;
	}
	if (wake)
		(void)iokit_port_notify(m->port, 0);
	if (error != 0)
		darwin_log("darwin: AppleParavirtGPU: pid %d: notification queue "
		    "%u: %d\n", ac->pid, nq, error);
	return (error);
}

/*
 * A submission done (by the host, or because it went): post its blocks.
 * A resource deletion done: the resource, kept for the host until now
 * (darwin_pvgpu_delete_resource), goes.
 */
static void
pvgpu_finish(struct pvgpu_submission *s, uint32_t status)
{
	struct darwin_pvgpu_accel_conn *ac;
	struct pvgpu_res *r = NULL;

	sx_slock(&pvgpu_sx);
	LIST_FOREACH(ac, &pvgpu_guests, link)
		if (ac->gid == s->gid)
			break;
	if (ac != NULL) {
		sx_xlock(&ac->lock);
		if (!PVGPU_MSG_IS_RES_DELETED(s))
			(void)pvgpu_post(ac, s->nq, s->blocks, status);
		else if (s->argsize >= sizeof(uint32_t)) {
			LIST_FOREACH(r, &ac->res, link)
				if (r->dying &&
				    r->id == *(uint32_t *)s->args)
					break;
			if (r != NULL)
				LIST_REMOVE(r, link);
		}
		sx_xunlock(&ac->lock);
	}
	sx_sunlock(&pvgpu_sx);
	if (r != NULL) {
		vm_object_deallocate(r->obj);
		free(r, M_TEMP);
	}
	pvgpu_msg_free(s);
}

/*
 * Memory the host's GPU can use in place: the first size bytes (a multiple
 * of DARWIN_GPU_PAGE) of obj, an OBJT_PHYS object, filled with zeroed
 * pages in aligned, physically contiguous 16K blocks.  The host imports its
 * mapping of such memory with agxdrm's GEM_USERPTR, which needs each 16K
 * GPU page to be one block (the kernel's pages are 4K); that is what lets
 * the host draw into guest buffers and IOSurfaces without copying them.
 * The pages are unmanaged (OBJT_PHYS): never paged out, freed with obj.
 * ENOMEM if the blocks can't be found; the pages made so far stay in obj.
 */
int
darwin_gpu_pages(vm_object_t obj, vm_size_t size)
{
	const u_int n = DARWIN_GPU_PAGE / PAGE_SIZE;
	vm_pindex_t pi;
	vm_page_t m;
	u_int i, tries;

	KASSERT((size & (DARWIN_GPU_PAGE - 1)) == 0,
	    ("darwin_gpu_pages: size %#jx", (uintmax_t)size));
	VM_OBJECT_WLOCK(obj);
	for (pi = 0; pi < atop(size); pi += n) {
		tries = 0;
		while ((m = vm_page_alloc_contig(obj, pi, VM_ALLOC_NORMAL |
		    VM_ALLOC_ZERO, n, 0, ~(vm_paddr_t)0, DARWIN_GPU_PAGE, 0,
		    VM_MEMATTR_DEFAULT)) == NULL) {
			VM_OBJECT_WUNLOCK(obj);
			if (tries++ >= 3)
				return (ENOMEM);
			if (vm_page_reclaim_contig(VM_ALLOC_NORMAL, n, 0,
			    ~(vm_paddr_t)0, DARWIN_GPU_PAGE, 0) == ENOMEM)
				vm_wait(NULL);
			VM_OBJECT_WLOCK(obj);
		}
		for (i = 0; i < n; i++) {
			if ((m[i].flags & PG_ZERO) == 0)
				pmap_zero_page(&m[i]);
			vm_page_valid(&m[i]);
			vm_page_xunbusy(&m[i]);
		}
	}
	VM_OBJECT_WUNLOCK(obj);
	return (0);
}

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

	iokit_port_release(m->port);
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

/* Take m's mapping out of the opener, if it is still all there. */
static void
pvgpu_shm_unmap(struct darwin_pvgpu_accel_conn *ac, struct pvgpu_shm *m)
{
	vm_map_t map = &ac->vm->vm_map;
	vm_map_entry_t entry;

	if (m->uaddr == 0 || curproc->p_vmspace != ac->vm)
		return;
	vm_map_lock(map);
	if (vm_map_lookup_entry(map, m->uaddr, &entry) &&
	    entry->start == m->uaddr && entry->end == m->uaddr + m->size &&
	    (entry->eflags & MAP_ENTRY_IS_SUB_MAP) == 0 &&
	    entry->object.vm_object == m->obj)
		(void)vm_map_delete(map, m->uaddr, m->uaddr + m->size);
	vm_map_unlock(map);
	m->uaddr = 0;
}

static int
darwin_pvgpu_accel_open(void *arg __unused, uint32_t type, struct proc *p,
    void **privp)
{
	struct darwin_pvgpu_accel_conn *ac;

	ac = malloc(sizeof(*ac), M_TEMP, M_WAITOK | M_ZERO);
	ac->type = type;
	ac->vm = p->p_vmspace;
	ac->pid = p->p_pid;
	sx_init(&ac->lock, "darwin pvgpu conn");
	LIST_INIT(&ac->shms);
	LIST_INIT(&ac->cqs);
	LIST_INIT(&ac->res);
	sx_xlock(&pvgpu_sx);
	ac->gid = ++pvgpu_next_gid;
	LIST_INSERT_HEAD(&pvgpu_guests, ac, link);
	sx_xunlock(&pvgpu_sx);
	*privp = ac;
	return (0);
}

static void
darwin_pvgpu_accel_close(void *priv)
{
	struct darwin_pvgpu_accel_conn *ac = priv;
	struct pvgpu_submissions gone = TAILQ_HEAD_INITIALIZER(gone);
	struct pvgpu_submission *s, *ns;
	struct pvgpu_shm *m;
	struct pvgpu_cq *q;
	struct pvgpu_res *r;

	sx_xlock(&pvgpu_sx);
	LIST_REMOVE(ac, link);
	sx_xunlock(&pvgpu_sx);
	/* its submissions go unanswered: there is no one to answer */
	mtx_lock(&pvgpu_host_mtx);
	/* (a method someone waits for is its waiter's to free) */
	TAILQ_FOREACH_SAFE(s, &pvgpu_pending, link, ns)
		if (s->gid == ac->gid && s->wait == PVGPU_W_NONE) {
			TAILQ_REMOVE(&pvgpu_pending, s, link);
			TAILQ_INSERT_TAIL(&gone, s, link);
		}
	TAILQ_FOREACH_SAFE(s, &pvgpu_inflight, link, ns)
		if (s->gid == ac->gid && s->wait == PVGPU_W_NONE) {
			TAILQ_REMOVE(&pvgpu_inflight, s, link);
			TAILQ_INSERT_TAIL(&gone, s, link);
		}
	/*
	 * The host is told, after anything of this guest's it has already
	 * taken: it holds mappings of the guest's resources and surfaces,
	 * and the objects made on them, which nothing else would ever
	 * release (a client that exits deletes nothing; its memory stayed
	 * with the host until the host went).
	 */
	if (pvgpu_host_attached) {
		s = malloc(sizeof(*s), M_TEMP, M_NOWAIT | M_ZERO);
		if (s != NULL) {
			s->kind = PVGPU_MSG_METHOD;
			s->queue = PVGPU_HOST_GUEST_GONE;
			s->gid = ac->gid;
			s->pid = ac->pid;
			s->seq = ++pvgpu_host_seq;
			TAILQ_INSERT_TAIL(&pvgpu_pending, s, link);
			wakeup(&pvgpu_pending);
		}
	}
	mtx_unlock(&pvgpu_host_mtx);
	while ((s = TAILQ_FIRST(&gone)) != NULL) {
		TAILQ_REMOVE(&gone, s, link);
		pvgpu_msg_free(s);
	}

	if (ac->dirty != NULL)
		pvgpu_shm_free(ac->dirty);
	while ((m = LIST_FIRST(&ac->shms)) != NULL) {
		LIST_REMOVE(m, link);
		pvgpu_shm_free(m);
	}
	while ((q = LIST_FIRST(&ac->cqs)) != NULL) {
		LIST_REMOVE(q, link);
		free(q, M_TEMP);
	}
	while ((r = LIST_FIRST(&ac->res)) != NULL) {
		LIST_REMOVE(r, link);
		vm_object_deallocate(r->obj);
		free(r, M_TEMP);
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

static darwin_seen_t pvgpu_traps_seen;
static int darwin_pvgpu_submit(struct darwin_pvgpu_accel_conn *ac,
    const uint64_t *args);
static int darwin_pvgpu_delete_resource(struct darwin_pvgpu_accel_conn *ac,
    uint32_t id);

static int
darwin_pvgpu_accel_trap(void *priv, uint32_t index, const uint64_t *args)
{
	struct darwin_pvgpu_accel_conn *ac = priv;
	struct pvgpu_shm *m;

	switch (index) {
	case 0:		/* PVGPU_T_SUBMIT, below */
		return (darwin_pvgpu_submit(ac, args));
	case 1:		/* PVGPU_T_DELETE_RESOURCE, below */
		return (darwin_pvgpu_delete_resource(ac, (uint32_t)args[0]));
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
	if (darwin_first_seen(pvgpu_traps_seen, index))
		darwin_log("darwin: AppleParavirtDeviceUserClient: pid %d (%s) "
		    "trap %#x not implemented\n", curproc->p_pid,
		    curproc->p_comm, index);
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
	m->dataqueue = true;
	if ((kr = pvgpu_shm_map(ac, m, 0)) != 0) {
		pvgpu_shm_free(m);
		return (kr);
	}
	sx_xlock(&ac->lock);
	m->id = ++ac->next_id;
	LIST_INSERT_HEAD(&ac->shms, m, link);
	sx_xunlock(&ac->lock);
	out = c->struct_out;
	memset(out, 0, 16);
	*(uint64_t *)out = m->uaddr;
	*(uint32_t *)(out + 8) = m->id;
	c->struct_out_size = 16;
	c->scalar_out_cnt = 0;
	return (0);
}

/* Method 14: in[0] bytes of device shmem, mapped; out {addr, size, ID}. */
static int
darwin_pvgpu_create_shmem(struct darwin_pvgpu_accel_conn *ac,
    struct iokit_call *c)
{
	struct pvgpu_shm *m;
	uint8_t *out;
	int kr;

	if (c->scalar_in_cnt < 1 || c->struct_out_size < 16 ||
	    c->scalar_in[0] == 0 || c->scalar_in[0] > PVGPU_SHMEM_MAX)
		return (0xe00002c2);		/* kIOReturnBadArgument */
	m = pvgpu_shm_alloc(c->scalar_in[0]);
	if ((kr = pvgpu_shm_map(ac, m, 0)) != 0) {
		pvgpu_shm_free(m);
		return (kr);
	}
	sx_xlock(&ac->lock);
	m->id = ++ac->next_id;
	LIST_INSERT_HEAD(&ac->shms, m, link);
	sx_xunlock(&ac->lock);
	out = c->struct_out;
	*(uint64_t *)out = m->uaddr;
	*(uint32_t *)(out + 8) = (uint32_t)c->scalar_in[0];
	*(uint32_t *)(out + 12) = m->id;
	c->struct_out_size = 16;
	c->scalar_out_cnt = 0;
	return (0);
}

/* Method 15: shmem in[0] goes, and its mapping with it. */
static int
darwin_pvgpu_destroy_shmem(struct darwin_pvgpu_accel_conn *ac,
    struct iokit_call *c)
{
	struct pvgpu_shm *m;

	if (c->scalar_in_cnt < 1)
		return (0xe00002c2);		/* kIOReturnBadArgument */
	sx_xlock(&ac->lock);
	LIST_FOREACH(m, &ac->shms, link)
		if (m->id == c->scalar_in[0])
			break;
	if (m != NULL)
		LIST_REMOVE(m, link);
	sx_xunlock(&ac->lock);
	if (m == NULL)
		return (0xe00002f0);		/* kIOReturnNotFound */
	pvgpu_shm_unmap(ac, m);
	pvgpu_shm_free(m);
	c->scalar_out_cnt = 0;
	c->struct_out_size = 0;
	return (0);
}

/*
 * Enqueue len bytes in notification queue m (darwin_dataqueue_enqueue):
 * 0, or ENOSPC when full.  *wakep: whether the reader may be waiting, so
 * the notification port should be sent to.  ac->lock held.
 */
static int
pvgpu_dq_enqueue(struct pvgpu_shm *m, const void *data, uint32_t len,
    bool *wakep)
{

	return (darwin_dataqueue_enqueue(m->kva, m->size, data, len, wakep));
}

/*
 * IOConnectSetNotificationPort: IOGPUNotificationQueueCreate sets type 0
 * with its queue's ID as the reference; the queue keeps the port.
 */
static void
darwin_pvgpu_accel_notify_port(void *priv, uint32_t type __unused,
    void *port, uint64_t reference)
{
	struct darwin_pvgpu_accel_conn *ac = priv;
	struct pvgpu_shm *m;
	void *old = port;

	sx_xlock(&ac->lock);
	LIST_FOREACH(m, &ac->shms, link)
		if (m->dataqueue && m->id == reference) {
			old = m->port;
			m->port = port;
			break;
		}
	sx_xunlock(&ac->lock);
	iokit_port_release(old);	/* the old, or an unknown queue's */
}

/*
 * Trap 0, IOGPUCommandQueueSubmitCommandBuffers for one command buffer
 * (IOConnectTrap4: queue ID, the arguments' size (<= 64), their address,
 * a u32 out).  The arguments (48 bytes from IOGPU here): u32 4 and u32 3
 * (the command buffer's device shmem IDs, it seems), then at 0x10 and
 * 0x18 the "scheduled" and "completed" blocks: IOGPU counts two
 * notifications when the first isn't 0.  Each completion is a 40-byte
 * notification queue entry, {block, GPU start, GPU end (both
 * mach_absolute_time), u32 status, u64}, which
 * IOGPUNotificationQueueDispatchAvailableCompletionNotifications invokes
 * and releases.
 *
 * With no GPU yet, every command buffer completes at once, status 0;
 * its commands are not run.
 */
#define	PVGPU_T_SUBMIT		0
#define	PVGPU_SUBMIT_MAX	64
#define	PVGPU_SUBMIT_SCHEDULED	0x10
#define	PVGPU_SUBMIT_COMPLETED	0x18
#define	PVGPU_COMPLETION_SIZE	40

static int
darwin_pvgpu_submit(struct darwin_pvgpu_accel_conn *ac, const uint64_t *args)
{
	uint8_t sub[PVGPU_SUBMIT_MAX];
	struct pvgpu_submission *s;
	struct pvgpu_cq *q;
	uint64_t blocks[2];
	uint32_t stamp, nq;

	if (args[1] < PVGPU_SUBMIT_COMPLETED + 8 || args[1] > PVGPU_SUBMIT_MAX ||
	    copyin((void *)(uintptr_t)args[2], sub, args[1]) != 0)
		return (0xe00002c2);		/* kIOReturnBadArgument */
	blocks[0] = *(uint64_t *)(sub + PVGPU_SUBMIT_SCHEDULED);
	blocks[1] = *(uint64_t *)(sub + PVGPU_SUBMIT_COMPLETED);
	s = malloc(sizeof(*s), M_TEMP, M_WAITOK | M_ZERO);
	s->args = malloc(args[1], M_TEMP, M_WAITOK);
	sx_xlock(&ac->lock);
	LIST_FOREACH(q, &ac->cqs, link)
		if (q->id == args[0])
			break;
	if (q == NULL || q->nq == 0) {
		sx_xunlock(&ac->lock);
		pvgpu_msg_free(s);
		return (0xe00002c2);
	}
	nq = q->nq;
	stamp = ++ac->submits;
	/* a host runs it, or it completes now */
	mtx_lock(&pvgpu_host_mtx);
	if (pvgpu_host_attached) {
		s->seq = ++pvgpu_host_seq;
		s->gid = ac->gid;
		s->pid = ac->pid;
		s->kind = PVGPU_MSG_SUBMIT;
		s->queue = (uint32_t)args[0];
		s->nq = nq;
		s->argsize = (uint32_t)args[1];
		memcpy(s->args, sub, args[1]);
		memcpy(s->blocks, blocks, sizeof(blocks));
		TAILQ_INSERT_TAIL(&pvgpu_pending, s, link);
		wakeup(&pvgpu_pending);
		s = NULL;
	}
	mtx_unlock(&pvgpu_host_mtx);
	if (s != NULL) {
		(void)pvgpu_post(ac, nq, blocks, 0);
		pvgpu_msg_free(s);
	}
	sx_xunlock(&ac->lock);
	if (args[3] != 0)
		(void)copyout(&stamp, (void *)(uintptr_t)args[3],
		    sizeof(stamp));
	return (0);
}

/*
 * The driver's own methods that make and release objects (selectors from
 * its IOConnectCallMethod calls): 0x100 a texture, 0x101 a state object
 * (sampler, depth-stencil, render or compute pipeline, fence,
 * rasterization rate map), 0x102 a texture released, 0x103 another
 * object released, 0x104 a function variant, 0x105 a texture view (of a
 * texture, buffer or heap), 0x106 its release, 0x10a a compute pipeline's
 * second part, 0x10c a heap texture's size and alignment, 0x10d a
 * rasterization rate map reset.  0x109 is the device info (above).  The
 * struct input is the operation the driver serialized; the scalar out
 * (stored by the driver, not checked) is 0 here.
 */
#define	PVGPU_UC_OBJ_FIRST	0x100
#define	PVGPU_UC_OBJ_LAST	0x10d

/*
 * The methods whose caller reads the host's reply as soon as the call
 * returns, so the call waits for the host to complete it.  0x10a, a
 * compute pipeline: its first 16 bytes name a 48-byte reply area in the
 * guest's memory {u32 resource, u32 0, u64 offset}, which the host fills
 * with {u32 key, u32 value} pairs (1 maxTotalThreadsPerThreadgroup, 2 a
 * flag, 3 threadExecutionWidth, 4 staticThreadgroupMemoryLength);
 * -[AppleParavirtComputePipelineState parseReply:] reads them right after
 * IOConnectCallMethod.  Unanswered, VideoToolbox's kernels had a
 * threadExecutionWidth of 0 and every dispatch was empty.
 */
#define	PVGPU_UC_COMPUTE_PIPELINE	0x10a
#define	PVGPU_METHOD_WAIT	10	/* s: a host that never answers */

static bool
pvgpu_method_waits(uint32_t selector)
{

	return (selector == PVGPU_UC_COMPUTE_PIPELINE);
}

/*
 * A copy of c's struct input to the host, if one is attached, after plen
 * bytes of what the kernel made of it (prefix).  A method the caller needs
 * answered (pvgpu_method_waits) is marked so in the message (nq 1) and
 * waits here until the host completes it, the host goes, PVGPU_METHOD_WAIT
 * passes, or the caller is signalled.
 */
static void
pvgpu_forward_method(struct darwin_pvgpu_accel_conn *ac,
    struct iokit_call *c, const void *prefix, uint32_t plen)
{
	struct pvgpu_submission *s;
	uint32_t len;
	int error = 0;

	if (!atomic_load_bool(&pvgpu_host_attached))
		return;
	len = MIN(c->struct_in_size, PVGPU_HOST_PAYLOAD_MAX - plen);
	if (len < c->struct_in_size)
		darwin_log("darwin: AppleParavirtGPU: pid %d: method %#x's input "
		    "(%u bytes) cut to %u for the host\n", ac->pid,
		    c->selector, c->struct_in_size, len);
	s = malloc(sizeof(*s), M_TEMP, M_WAITOK | M_ZERO);
	s->args = malloc(MAX(plen + len, 1), M_TEMP, M_WAITOK);
	if (plen != 0)
		memcpy(s->args, prefix, plen);
	memcpy(s->args + plen, c->struct_in, len);
	s->argsize = plen + len;
	s->kind = PVGPU_MSG_METHOD;
	s->queue = c->selector;
	s->gid = ac->gid;
	s->pid = ac->pid;
	if (pvgpu_method_waits(c->selector)) {
		s->wait = PVGPU_W_PENDING;
		s->nq = 1;		/* to the host: complete it */
	}
	mtx_lock(&pvgpu_host_mtx);
	if (!pvgpu_host_attached) {
		mtx_unlock(&pvgpu_host_mtx);
		pvgpu_msg_free(s);
		return;
	}
	s->seq = ++pvgpu_host_seq;
	TAILQ_INSERT_TAIL(&pvgpu_pending, s, link);
	wakeup(&pvgpu_pending);
	if (s->wait == PVGPU_W_NONE) {
		mtx_unlock(&pvgpu_host_mtx);
		return;
	}
	while (s->wait != PVGPU_W_ANSWERED && error == 0)
		error = msleep(s, &pvgpu_host_mtx, PCATCH, "pvgpum",
		    PVGPU_METHOD_WAIT * hz);
	/* not answered: take it back from wherever it is */
	if (s->wait == PVGPU_W_PENDING)
		TAILQ_REMOVE(&pvgpu_pending, s, link);
	else if (s->wait == PVGPU_W_TAKEN)
		TAILQ_REMOVE(&pvgpu_inflight, s, link);
	mtx_unlock(&pvgpu_host_mtx);
	if (error == EWOULDBLOCK)
		darwin_log("darwin: AppleParavirtGPU: pid %d: method %#x: no answer "
		    "from the host in %d s\n", ac->pid, c->selector,
		    PVGPU_METHOD_WAIT);
	pvgpu_msg_free(s);
}

/* Anonymous zero-filled memory in the opener (the caller), read-write. */
static int
pvgpu_anon_map(struct darwin_pvgpu_accel_conn *ac, vm_size_t size,
    vm_offset_t *addrp)
{
	vm_map_t map = &ac->vm->vm_map;
	vm_offset_t addr = 0;

	if (curproc->p_vmspace != ac->vm)
		return (0xe00002c2);		/* kIOReturnBadArgument */
	if (vm_map_find(map, NULL, 0, &addr, round_page(size), 0,
	    VMFS_ANY_SPACE, VM_PROT_READ | VM_PROT_WRITE,
	    VM_PROT_READ | VM_PROT_WRITE, 0) != KERN_SUCCESS)
		return (0xe00002bd);		/* kIOReturnNoMemory */
	(void)vm_map_inherit(map, addr, addr + round_page(size),
	    VM_INHERIT_NONE);
	*addrp = addr;
	return (0);
}

/* obj (size bytes) mapped into the opener, read-write; its own reference. */
static int
pvgpu_obj_map(struct darwin_pvgpu_accel_conn *ac, vm_object_t obj,
    vm_size_t size, vm_offset_t *addrp)
{
	vm_map_t map = &ac->vm->vm_map;
	vm_offset_t addr = 0;

	if (curproc->p_vmspace != ac->vm)
		return (0xe00002c2);		/* kIOReturnBadArgument */
	vm_object_reference(obj);
	if (vm_map_find(map, obj, 0, &addr, size, 0,
	    VMFS_ALIGNED_SPACE(ilog2(DARWIN_GPU_PAGE)),
	    VM_PROT_READ | VM_PROT_WRITE, VM_PROT_READ | VM_PROT_WRITE, 0) !=
	    KERN_SUCCESS) {
		vm_object_deallocate(obj);
		return (0xe00002bd);		/* kIOReturnNoMemory */
	}
	(void)vm_map_inherit(map, addr, addr + size, VM_INHERIT_NONE);
	*addrp = addr;
	return (0);
}

/*
 * A resource on the client's own memory (type 0x80: its address at 56 of
 * the arguments; CoreAnimation's text and images, drawn by the CPU into
 * memory it allocated, are textures made this way).  xnu wires the
 * client's pages and gives them to the GPU.  Here the resource's object,
 * which the host maps and its GPU uses in place, takes the range over: it
 * is given what the range holds, then mapped there in place of what was.
 * What the client writes there afterwards, the host's GPU samples.  The
 * object's first mapping (at tmp) goes.  The range stays mapped when the
 * resource is deleted: the client allocated it and frees it.
 */
static int
pvgpu_client_range(struct darwin_pvgpu_accel_conn *ac, vm_object_t obj,
    vm_size_t objsize, vm_offset_t tmp, vm_offset_t addr, vm_size_t len)
{
	vm_map_t map = &ac->vm->vm_map;
	const vm_size_t chunk = 16 * PAGE_SIZE;
	vm_size_t o, n;
	char *buf;
	int rv;

	buf = malloc(chunk, M_TEMP, M_WAITOK);
	for (o = 0; o < len; o += n) {
		n = MIN(chunk, len - o);
		/* what isn't there to read is left zero */
		if (copyin((const void *)(addr + o), buf, n) == 0)
			(void)copyout(buf, (void *)(tmp + o), n);
	}
	free(buf, M_TEMP);
	(void)vm_map_remove(map, tmp, tmp + objsize);
	vm_object_reference(obj);
	rv = vm_map_fixed(map, obj, 0, addr, len, VM_PROT_READ | VM_PROT_WRITE,
	    VM_PROT_READ | VM_PROT_WRITE, 0);
	if (rv != KERN_SUCCESS) {
		vm_object_deallocate(obj);
		return (0xe00002bd);		/* kIOReturnNoMemory */
	}
	return (0);
}

static int
darwin_pvgpu_create_resource(struct darwin_pvgpu_accel_conn *ac,
    struct iokit_call *c)
{
	static struct timeval lastlog;
	static int curlog;
	struct pvgpu_res *r = NULL;
	vm_offset_t data = 0, shared;
	uint64_t size, gpu_va, caddr;
	uint32_t type, id;
	uint8_t *out;
	int kr;

	if (c->struct_in_size < RES_ARG_SIZE + 8 ||
	    c->struct_out_size < RES_OUT_MIN)
		return (0xe00002c2);		/* kIOReturnBadArgument */
	type = *(const uint32_t *)((const char *)c->struct_in + RES_ARG_TYPE);
	size = *(const uint64_t *)((const char *)c->struct_in + RES_ARG_SIZE);
	if (size > RES_MAX_SIZE)
		return (0xe00002bd);		/* kIOReturnNoMemory */
	sx_xlock(&ac->lock);
	if (ac->shared == 0 ||
	    ac->shared_used + RES_SHARED_SLOT > RES_SHARED_REGION) {
		/* the old region stays mapped: its slots are in use */
		if ((kr = pvgpu_anon_map(ac, RES_SHARED_REGION,
		    &shared)) != 0) {
			sx_xunlock(&ac->lock);
			return (kr);
		}
		ac->shared = shared;
		ac->shared_used = 0;
	}
	shared = ac->shared + ac->shared_used;
	ac->shared_used += RES_SHARED_SLOT;
	/* a failure past here wastes the slot, nothing else */
	if (size != 0) {
		r = malloc(sizeof(*r), M_TEMP, M_WAITOK | M_ZERO);
		/* in 16K blocks: the host's GPU uses it in place */
		r->size = roundup2(size, DARWIN_GPU_PAGE);
		r->type = type;
		r->obj = vm_pager_allocate(OBJT_PHYS, NULL, r->size,
		    VM_PROT_DEFAULT, 0, NULL);
		if (r->obj == NULL || darwin_gpu_pages(r->obj, r->size) != 0) {
			sx_xunlock(&ac->lock);
			if (r->obj != NULL)
				vm_object_deallocate(r->obj);
			free(r, M_TEMP);
			return (0xe00002bd);	/* kIOReturnNoMemory */
		}
		if ((kr = pvgpu_obj_map(ac, r->obj, r->size, &data)) != 0) {
			sx_xunlock(&ac->lock);
			vm_object_deallocate(r->obj);
			free(r, M_TEMP);
			return (kr);
		}
		caddr = *(const uint64_t *)((const char *)c->struct_in +
		    RES_ARG_CLIENT);
		if (type == RES_TYPE_CLIENT && caddr != 0 &&
		    (caddr & PAGE_MASK) == 0) {
			if ((kr = pvgpu_client_range(ac, r->obj, r->size, data,
			    caddr, round_page(size))) != 0) {
				sx_xunlock(&ac->lock);
				vm_object_deallocate(r->obj);
				free(r, M_TEMP);
				return (kr);
			}
			data = caddr;
			r->client = true;
		}
	}
	id = ++ac->next_res;
	if (r != NULL) {
		r->id = id;
		r->uaddr = data;
		LIST_INSERT_HEAD(&ac->res, r, link);
	}
	if (data != 0)
		gpu_va = data;
	else {
		if (ac->next_gpu_va == 0)
			ac->next_gpu_va = RES_GPU_VA_BASE;
		gpu_va = ac->next_gpu_va;
		ac->next_gpu_va += RES_GPU_VA_STRIDE;
	}
	sx_xunlock(&ac->lock);

	out = c->struct_out;
	memset(out, 0, c->struct_out_size);
	*(uint64_t *)(out + RES_OUT_GPU_VA) = gpu_va;
	*(uint64_t *)(out + RES_OUT_CPU) = data;
	*(uint64_t *)(out + RES_OUT_SHARED) = shared;
	*(uint32_t *)(out + RES_OUT_ID) = id;
	*(uint64_t *)(out + RES_OUT_RESIDENT) = round_page(size);
	*(uint64_t *)(out + RES_OUT_TRACE_ID) = id;
	*(uint64_t *)(out + RES_OUT_GPU_VA_LEN) = round_page(size);
	c->scalar_out_cnt = 0;
	if (ppsratecheck(&lastlog, &curlog, 5))
		darwin_log("darwin: AppleParavirtGPU: pid %d resource %u type %#x "
		    "size %ju\n", curproc->p_pid, id, type, (uintmax_t)size);
	/* the host: {u32 ID, u32 type, u64 GPU address}, then the input */
	{
		struct {
			uint32_t id, type;
			uint64_t gpu_va;
		} made = { id, type, gpu_va };

		pvgpu_forward_method(ac, c, &made, sizeof(made));
	}
	return (0);
}

/*
 * Trap 1 (IOConnectTrap1(connect, 1, resource ID)): a resource deleted.
 * IOGPU.framework calls it from IOGPUResource's finalize, when the
 * client lets the resource go; it retries while the answer is
 * kIOReturnBusy and takes anything else as done.  Its memory goes as
 * xnu's goes with the resource: the client's mapping is removed and
 * the resource's reference on the object dropped.  The host, which may
 * have it mapped for work still on the GPU, is told after everything the
 * guest sent before it (method PVGPU_HOST_RES_DELETED, {u32 the ID}, nq 1:
 * complete it) and keeps its own mapping until that work is done.  The
 * resource stays findable (host method 3) until the host completes that
 * message, as it may still map it for a message before; then pvgpu_finish
 * drops it.  Without this every resource lived until the device was
 * closed: the Language Chooser's animation made gigabytes of them in
 * minutes.
 */
static int
darwin_pvgpu_delete_resource(struct darwin_pvgpu_accel_conn *ac, uint32_t id)
{
	struct pvgpu_submission *s;
	struct pvgpu_res *r;
	vm_offset_t uaddr = 0;
	vm_size_t size = 0;
	uint32_t known;
	bool queued = false;

	sx_xlock(&ac->lock);
	known = ac->next_res;
	LIST_FOREACH(r, &ac->res, link)
		if (r->id == id && !r->dying)
			break;
	if (r != NULL) {
		r->dying = true;
		/* the client's own range stays the client's */
		uaddr = r->client ? 0 : r->uaddr;
		size = r->size;
		r->uaddr = 0;
	}
	sx_xunlock(&ac->lock);
	if (id == 0 || id > known)
		return (0xe00002c2);		/* kIOReturnBadArgument */
	/* the opener's own mapping (pvgpu_obj_map), if it is the caller */
	if (uaddr != 0 && curproc->p_vmspace == ac->vm)
		(void)vm_map_remove(&ac->vm->vm_map, uaddr, uaddr + size);

	/* a resource without memory has nothing here; the host may */
	s = malloc(sizeof(*s), M_TEMP, M_WAITOK | M_ZERO);
	s->args = malloc(sizeof(id), M_TEMP, M_WAITOK);
	memcpy(s->args, &id, sizeof(id));
	s->argsize = sizeof(id);
	s->kind = PVGPU_MSG_METHOD;
	s->queue = PVGPU_HOST_RES_DELETED;
	s->nq = 1;			/* to the host: complete it */
	s->gid = ac->gid;
	s->pid = ac->pid;
	mtx_lock(&pvgpu_host_mtx);
	if (pvgpu_host_attached) {
		s->seq = ++pvgpu_host_seq;
		TAILQ_INSERT_TAIL(&pvgpu_pending, s, link);
		wakeup(&pvgpu_pending);
		queued = true;
	}
	mtx_unlock(&pvgpu_host_mtx);
	/* no host: done now */
	if (!queued)
		pvgpu_finish(s, 0);
	return (0);
}

/*
 * A display swap, to the host (PVGPU_HOST_SWAP): it shows the layers'
 * surfaces once the GPU work submitted before is done.  Nothing without a
 * host; the swap completes on the vblank either way.
 */
static void
pvgpu_host_swap(const uint8_t *rec, uint32_t len)
{
	struct pvgpu_submission *s;

	if (!atomic_load_bool(&pvgpu_host_attached))
		return;
	s = malloc(sizeof(*s), M_TEMP, M_WAITOK | M_ZERO);
	s->args = malloc(len, M_TEMP, M_WAITOK);
	memcpy(s->args, rec, len);
	s->argsize = len;
	s->kind = PVGPU_MSG_METHOD;
	s->queue = PVGPU_HOST_SWAP;
	s->pid = curproc->p_pid;
	mtx_lock(&pvgpu_host_mtx);
	if (pvgpu_host_attached) {
		s->seq = ++pvgpu_host_seq;
		TAILQ_INSERT_TAIL(&pvgpu_pending, s, link);
		wakeup(&pvgpu_pending);
		s = NULL;
	}
	mtx_unlock(&pvgpu_host_mtx);
	if (s != NULL)
		pvgpu_msg_free(s);
}

static int
darwin_pvgpu_accel_method(void *priv, struct iokit_call *c)
{
	struct darwin_pvgpu_accel_conn *ac = priv;
	struct pvgpu_cq *q;
	uint8_t *out;
	uint32_t id;
	u_int i;

	switch (c->selector) {
	case PVGPU_UC_DEVICE_CONFIG: {
		uint64_t mem = ptoa((uint64_t)physmem);

		if (c->struct_out_size < PVGPU_CONFIG_SIZE)
			break;
		out = c->struct_out;
		memset(out, 0, PVGPU_CONFIG_SIZE);
		*(uint64_t *)(out + PVGPU_CONFIG_WORKING_SET) = mem / 4 * 3;
		*(uint64_t *)(out + PVGPU_CONFIG_SHARED_MEM) = mem;
		*(uint64_t *)(out + PVGPU_CONFIG_MAX_RESOURCE) = mem / 2;
		c->struct_out_size = PVGPU_CONFIG_SIZE;
		c->scalar_out_cnt = 0;
		return (0);
	}
	case PVGPU_UC_GID_GROUP:
		if (c->struct_out_size < 16)
			break;
		out = c->struct_out;
		*(uint64_t *)out = atomic_fetchadd_64(&darwin_pvgpu_next_gid,
		    PVGPU_GID_GROUP_SIZE);
		*(uint64_t *)(out + 8) = *(uint64_t *)out +
		    PVGPU_GID_GROUP_SIZE;
		c->struct_out_size = 16;
		c->scalar_out_cnt = 0;
		return (0);
	case PVGPU_UC_CREATE_RESOURCE:
		return (darwin_pvgpu_create_resource(ac, c));
	case PVGPU_UC_CREATE_SHMEM:
		return (darwin_pvgpu_create_shmem(ac, c));
	case PVGPU_UC_DESTROY_SHMEM:
		return (darwin_pvgpu_destroy_shmem(ac, c));
	case PVGPU_UC_CREATE_CQ:
		if (c->struct_out_size < 16)
			break;
		q = malloc(sizeof(*q), M_TEMP, M_WAITOK | M_ZERO);
		sx_xlock(&ac->lock);
		id = q->id = ++ac->next_id;
		LIST_INSERT_HEAD(&ac->cqs, q, link);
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
		sx_xlock(&ac->lock);
		LIST_FOREACH(q, &ac->cqs, link)
			if (q->id == c->scalar_in[0])
				q->nq = (uint32_t)c->scalar_in[1];
		sx_xunlock(&ac->lock);
		c->scalar_out_cnt = 0;
		c->struct_out_size = 0;
		return (0);
	case PVGPU_UC_DEVICE_INFO:
		if (c->struct_out_size < PVGPU_DEVINFO_SIZE +
		    PVGPU_FEATURES_SIZE)
			break;
		out = c->struct_out;
		memset(out, 0, c->struct_out_size);
		for (i = 0; i < nitems(pvgpu_devinfo); i++) {
			*(uint32_t *)(out + 4 * pvgpu_devinfo[i].index) =
			    pvgpu_devinfo[i].value;
			out[PVGPU_DEVINFO_DEFINED + pvgpu_devinfo[i].index] = 1;
		}
		*(uint32_t *)(out + PVGPU_DEVINFO_SHADER_MAJOR) = 3;
		*(uint32_t *)(out + PVGPU_DEVINFO_SHADER_MINOR) = 2;
		out[PVGPU_DEVINFO_SIZE + 0] = 1;	/* features: valid */
		/*
		 * supportsTextureDescriptor2: without it a texture's usage
		 * must fit the first descriptor's 8 bits, and the plugin
		 * refuses the others ("Cannot create a texture with this
		 * usage on this host"): CoreAnimation's surface textures in
		 * WindowServer, every frame.  With it the texture
		 * operations carry the second descriptor (39 bytes, usage
		 * 32 bits; pvgpuhost's texture_descriptor2).
		 */
		out[PVGPU_DEVINFO_SIZE + PVGPU_FEAT_TEXDESC2] = 1;
		/*
		 * supportsSwizzledTextures goes with it: a plain texture
		 * (operation 0x34) carries the second descriptor only with
		 * this; with the one above alone it is serialized into the
		 * first, whose assertion on the usage aborts the process
		 * (WindowServer).  The swizzle is the descriptor's last
		 * four bytes.
		 */
		out[PVGPU_DEVINFO_SIZE + PVGPU_FEAT_SWIZZLE] = 1;
		/*
		 * supportsSharedStorageHeaps: -[AppleParavirtHeap
		 * initWithDevice:descriptor:] makes a heap of shared storage
		 * only with it.  CoreAnimation's transient surface heap is
		 * one (8 MB): "Context 1 failed to allocate 8388608-byte
		 * transient surface heap", 48 times a run, and the layers
		 * that go through it (the Language Chooser's background)
		 * never reached a frame.  A heap is a resource (kind 5); its
		 * textures are operations 0x15 and 0x38 (pvgpuhost).
		 *
		 * This flag alone changed nothing: -[AppleParavirtDevice
		 * newHeapWithDescriptor:] first asks supportsResourceHeaps,
		 * which is the metalHeaps feature and the device info's
		 * HeapBuffers and HeapTextures, and a heap of shared storage
		 * also needs SupportsSharedMemoryHeap in SupportFlags2024
		 * (pvgpu_devinfo[]).
		 */
		out[PVGPU_DEVINFO_SIZE + PVGPU_FEAT_HEAPS] = 1;
		out[PVGPU_DEVINFO_SIZE + PVGPU_FEAT_SHARED_HEAPS] = 1;
		c->struct_out_size = PVGPU_DEVINFO_SIZE + PVGPU_FEATURES_SIZE;
		c->scalar_out_cnt = 0;
		return (0);
	}
	/* the driver's object methods: the host sees them, in order */
	if (c->selector >= PVGPU_UC_OBJ_FIRST &&
	    c->selector <= PVGPU_UC_OBJ_LAST)
		pvgpu_forward_method(ac, c, NULL, 0);
	return (darwin_iokit_stub_method(&darwin_pvgpu_accel, ac->type, c));
}

static const struct iokit_uc_ops darwin_pvgpu_accel_ops = {
	.open = darwin_pvgpu_accel_open,
	.close = darwin_pvgpu_accel_close,
	.method = darwin_pvgpu_accel_method,
	.trap = darwin_pvgpu_accel_trap,
	.notify_port = darwin_pvgpu_accel_notify_port,
};

static const struct iokit_uc_ops darwin_pvgpu_fb_ops = {
	.open = darwin_pvgpu_fb_open,
	.close = darwin_pvgpu_fb_close,
	.method = darwin_pvgpu_fb_method,
	.notify_port = darwin_pvgpu_fb_notify_port,
};

/* ---- AppleParavirtGPUHost: see "The host side" above ---- */

struct pvgpu_host_conn {
	vm_object_t	sel;		/* method 2's choice, referenced */
	vm_size_t	sel_size;
};

static int
pvgpu_host_open(void *arg __unused, uint32_t type, struct proc *p,
    void **privp)
{
	struct pvgpu_host_conn *hc;

	if (type != 0)
		return (0xe00002c2);		/* kIOReturnBadArgument */
	if (p->p_ucred->cr_uid != 0 || jailed(p->p_ucred))
		return (0xe00002c1);		/* kIOReturnNotPrivileged */
	hc = malloc(sizeof(*hc), M_TEMP, M_WAITOK | M_ZERO);
	mtx_lock(&pvgpu_host_mtx);
	if (pvgpu_host_attached) {
		mtx_unlock(&pvgpu_host_mtx);
		free(hc, M_TEMP);
		return (0xe00002c5);		/* kIOReturnExclusiveAccess */
	}
	pvgpu_host_attached = true;
	mtx_unlock(&pvgpu_host_mtx);
	*privp = hc;
	return (0);
}

/* The host went: what it hadn't completed completes now (status 0). */
static void
pvgpu_host_close(void *priv)
{
	struct pvgpu_host_conn *hc = priv;
	struct pvgpu_submissions left = TAILQ_HEAD_INITIALIZER(left);
	struct pvgpu_submission *s, *ns;

	mtx_lock(&pvgpu_host_mtx);
	pvgpu_host_attached = false;
	/* methods waited for: unanswered, their waiters go on */
	TAILQ_FOREACH_SAFE(s, &pvgpu_inflight, link, ns)
		if (s->wait != PVGPU_W_NONE) {
			TAILQ_REMOVE(&pvgpu_inflight, s, link);
			s->wait = PVGPU_W_ANSWERED;
			wakeup(s);
		}
	TAILQ_FOREACH_SAFE(s, &pvgpu_pending, link, ns)
		if (s->wait != PVGPU_W_NONE) {
			TAILQ_REMOVE(&pvgpu_pending, s, link);
			s->wait = PVGPU_W_ANSWERED;
			wakeup(s);
		}
	TAILQ_CONCAT(&left, &pvgpu_inflight, link);
	TAILQ_CONCAT(&left, &pvgpu_pending, link);
	mtx_unlock(&pvgpu_host_mtx);
	while ((s = TAILQ_FIRST(&left)) != NULL) {
		TAILQ_REMOVE(&left, s, link);
		pvgpu_finish(s, 0);
	}
	if (hc->sel != NULL)
		vm_object_deallocate(hc->sel);
	free(hc, M_TEMP);
}

static int
pvgpu_host_wait(struct iokit_call *c)
{
	struct pvgpu_submission *s;
	uint8_t *out;
	int timo, error = 0;

	/* room for any message: the header and the largest payload */
	if (c->scalar_in_cnt < 1 || c->struct_out_size <
	    PVGPU_HOST_HEADER + PVGPU_HOST_PAYLOAD_MAX)
		return (0xe00002c2);
	timo = MAX(1, MIN(c->scalar_in[0], PVGPU_HOST_WAIT_MAX) * hz / 1000);
	mtx_lock(&pvgpu_host_mtx);
	while ((s = TAILQ_FIRST(&pvgpu_pending)) == NULL && error == 0)
		error = msleep(&pvgpu_pending, &pvgpu_host_mtx, PCATCH,
		    "pvgpuw", timo);
	if (s == NULL) {
		mtx_unlock(&pvgpu_host_mtx);
		return (error == EWOULDBLOCK ? 0xe00002d6 :	/* Timeout */
		    0xe00002eb);			/* kIOReturnAborted */
	}
	TAILQ_REMOVE(&pvgpu_pending, s, link);
	/* copied while held: a method's waiter may give up and free it */
	out = c->struct_out;
	memset(out, 0, PVGPU_HOST_HEADER);
	*(uint64_t *)out = s->seq;
	*(uint32_t *)(out + 8) = s->gid;
	*(uint32_t *)(out + 12) = s->pid;
	*(uint32_t *)(out + 16) = s->kind;
	*(uint32_t *)(out + 20) = s->queue;
	*(uint32_t *)(out + 24) = s->nq;
	*(uint32_t *)(out + 28) = s->argsize;
	memcpy(out + PVGPU_HOST_HEADER, s->args, s->argsize);
	c->struct_out_size = PVGPU_HOST_HEADER + s->argsize;
	c->scalar_out_cnt = 0;
	/*
	 * a submission, a method someone waits for, or a resource deletion
	 * (its memory kept until then) wants the answer
	 */
	if (s->kind == PVGPU_MSG_SUBMIT || s->wait != PVGPU_W_NONE ||
	    PVGPU_MSG_IS_RES_DELETED(s)) {
		if (s->wait != PVGPU_W_NONE)
			s->wait = PVGPU_W_TAKEN;
		TAILQ_INSERT_TAIL(&pvgpu_inflight, s, link);
		s = NULL;
	}
	mtx_unlock(&pvgpu_host_mtx);
	if (s != NULL)
		pvgpu_msg_free(s);
	return (0);
}

/*
 * The GPU work submitted until now is done (or the host went, or half a
 * second passed, or a signal came): for a CPU about to touch memory the
 * GPU uses.  The host's GPU works on the guest's memory itself, with no
 * copy taken when a command buffer is submitted, as a host that copies
 * dirty resources takes one: a CPU that reads what the GPU was asked to
 * draw, or writes what it was asked to read, waits for it here.
 * IOSurfaceLock's trap calls this (darwin_iosurface.c): the lock is where
 * a client's CPU access begins.  (Not every lock traps; what keeps a
 * client from REUSING a surface the GPU still needs is the surface's use
 * count, darwin_ios_use.)
 */
void
darwin_pvgpu_cpu_access(void)
{
	struct pvgpu_submission *s;
	uint64_t until;
	int error = 0, left = hz / 2;
	bool busy;

	mtx_lock(&pvgpu_host_mtx);
	until = pvgpu_host_seq;
	while (pvgpu_host_attached && error == 0 && left > 0) {
		busy = false;
		TAILQ_FOREACH(s, &pvgpu_inflight, link)
			if (s->kind == PVGPU_MSG_SUBMIT && s->seq <= until)
				busy = true;
		TAILQ_FOREACH(s, &pvgpu_pending, link)
			if (s->kind == PVGPU_MSG_SUBMIT && s->seq <= until)
				busy = true;
		if (!busy)
			break;
		error = msleep(&pvgpu_inflight, &pvgpu_host_mtx, PCATCH,
		    "pvgpuc", MAX(1, hz / 100));
		left -= MAX(1, hz / 100);
		if (error == EWOULDBLOCK)
			error = 0;
	}
	mtx_unlock(&pvgpu_host_mtx);
}

static int
pvgpu_host_complete(struct iokit_call *c)
{
	struct pvgpu_submission *s;

	if (c->scalar_in_cnt < 2)
		return (0xe00002c2);
	mtx_lock(&pvgpu_host_mtx);
	TAILQ_FOREACH(s, &pvgpu_inflight, link)
		if (s->seq == c->scalar_in[0])
			break;
	if (s != NULL) {
		TAILQ_REMOVE(&pvgpu_inflight, s, link);
		wakeup(&pvgpu_inflight);	/* darwin_pvgpu_cpu_access */
	}
	if (s != NULL && s->wait != PVGPU_W_NONE) {
		/* a method: its waiter goes on (and frees it) */
		s->wait = PVGPU_W_ANSWERED;
		wakeup(s);
		mtx_unlock(&pvgpu_host_mtx);
		c->scalar_out_cnt = 0;
		c->struct_out_size = 0;
		return (0);
	}
	mtx_unlock(&pvgpu_host_mtx);
	if (s == NULL)
		return (0xe00002f0);		/* kIOReturnNotFound */
	pvgpu_finish(s, (uint32_t)c->scalar_in[1]);
	c->scalar_out_cnt = 0;
	c->struct_out_size = 0;
	return (0);
}

static int
pvgpu_host_select(struct pvgpu_host_conn *hc, struct iokit_call *c)
{
	struct darwin_pvgpu_accel_conn *ac;
	struct pvgpu_shm *m = NULL;
	struct pvgpu_res *r = NULL;
	vm_object_t obj = NULL;
	vm_size_t size = 0;

	if (c->scalar_in_cnt < 2 || c->scalar_out_cnt < 1)
		return (0xe00002c2);
	sx_slock(&pvgpu_sx);
	LIST_FOREACH(ac, &pvgpu_guests, link)
		if (ac->gid == c->scalar_in[0])
			break;
	if (ac != NULL && c->selector == PVGPU_HOST_SELECT) {
		sx_slock(&ac->lock);
		LIST_FOREACH(m, &ac->shms, link)
			if (m->id == c->scalar_in[1])
				break;
		if (m != NULL) {
			obj = m->obj;
			size = m->size;
			vm_object_reference(obj);
		}
		sx_sunlock(&ac->lock);
	} else if (ac != NULL) {
		sx_slock(&ac->lock);
		LIST_FOREACH(r, &ac->res, link)
			if (r->id == c->scalar_in[1])
				break;
		if (r != NULL) {
			obj = r->obj;
			size = r->size;
			vm_object_reference(obj);
		}
		sx_sunlock(&ac->lock);
	}
	sx_sunlock(&pvgpu_sx);
	if (obj == NULL)
		return (0xe00002f0);		/* kIOReturnNotFound */
	if (hc->sel != NULL)
		vm_object_deallocate(hc->sel);
	hc->sel = obj;
	hc->sel_size = size;
	c->scalar_out[0] = size;
	c->scalar_out_cnt = 1;
	c->struct_out_size = 0;
	return (0);
}

/*
 * Method 4: an IOSurface to map (scalars: its ID and, optionally, a plane
 * of a planar surface); out its size and the plane's shape: width,
 * height, bytes per row, format and (a sixth output, if asked for) the
 * plane's offset in the mapping (the whole surface is mapped).
 */
static int
pvgpu_host_select_surface(struct pvgpu_host_conn *hc, struct iokit_call *c)
{
	vm_object_t obj;
	vm_size_t size;
	uint64_t shape[5];
	uint32_t plane;

	if (c->scalar_in_cnt < 1 || c->scalar_out_cnt < 5)
		return (0xe00002c2);
	plane = c->scalar_in_cnt >= 2 ? (uint32_t)c->scalar_in[1] : 0;
	if (!darwin_iosurface_object((uint32_t)c->scalar_in[0], plane, &obj,
	    &size, shape))
		return (0xe00002f0);		/* kIOReturnNotFound */
	if (hc->sel != NULL)
		vm_object_deallocate(hc->sel);
	hc->sel = obj;
	hc->sel_size = size;
	c->scalar_out[0] = size;
	memcpy(&c->scalar_out[1], shape, 4 * sizeof(shape[0]));
	if (c->scalar_out_cnt >= 6) {
		c->scalar_out[5] = shape[4];
		c->scalar_out_cnt = 6;
	} else
		c->scalar_out_cnt = 5;
	c->struct_out_size = 0;
	return (0);
}

/*
 * Method 5: input from the host's window, to the Apple root's pointer and
 * keyboard (darwin_hidevent.c): scalars kind and its three values.
 */
static int
pvgpu_host_input(struct iokit_call *c)
{
	const uint64_t *a = c->scalar_in;

	if (c->scalar_in_cnt < 4)
		return (0xe00002c2);
	c->scalar_out_cnt = 0;
	c->struct_out_size = 0;
	switch (a[0]) {
	case PVGPU_INPUT_POINTER:
		darwin_hidevent_pointer((int32_t)a[1], (int32_t)a[2],
		    (uint32_t)a[3]);
		return (0);
	case PVGPU_INPUT_SCROLL:
		darwin_hidevent_scroll((int32_t)a[1], (int32_t)a[2]);
		return (0);
	case PVGPU_INPUT_KEY:
		darwin_hidevent_key((uint32_t)a[1], (uint32_t)a[2], a[3] != 0);
		return (0);
	}
	return (0xe00002c2);
}

static int
pvgpu_host_method(void *priv, struct iokit_call *c)
{

	switch (c->selector) {
	case PVGPU_HOST_INPUT:
		return (pvgpu_host_input(c));
	case PVGPU_HOST_WAIT:
		return (pvgpu_host_wait(c));
	case PVGPU_HOST_COMPLETE:
		return (pvgpu_host_complete(c));
	case PVGPU_HOST_SELECT:
	case PVGPU_HOST_SELECT_RES:
		return (pvgpu_host_select(priv, c));
	case PVGPU_HOST_SELECT_SURFACE:
		return (pvgpu_host_select_surface(priv, c));
	}
	return (0xe00002c7);			/* kIOReturnUnsupported */
}

static int
pvgpu_host_memory(void *priv, uint32_t type, struct vm_object **objp,
    uint64_t *sizep, int *protp __unused)
{
	struct pvgpu_host_conn *hc = priv;

	if (type != 0 || hc->sel == NULL)
		return (0xe00002c2);
	vm_object_reference(hc->sel);
	*objp = hc->sel;
	*sizep = hc->sel_size;
	return (0);
}

static const struct iokit_uc_ops pvgpu_host_ops = {
	.open = pvgpu_host_open,
	.close = pvgpu_host_close,
	.method = pvgpu_host_method,
	.memory = pvgpu_host_memory,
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
	struct iokit_object *armio, *dev, *gpu, *fb, *host;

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
	/*
	 * IOMobileFramebufferRelbufInfo enables notification type 7 (a
	 * swap's buffers released, see IOMFB_NOTIFY_SWAP_DONE) only when this
	 * is set; without it QuartzCore logged "relbuf info notification
	 * enable failed" and WindowServer never learned its buffers were free.
	 */
	iokit_entry_set_property(fb, "SupportRelbufInfoCb",
	    iokit_value_number(1, 32));
	darwin_pvgpu_modes(fb);
	darwin_pvgpu_surface = darwin_iosurface_create_kernel(PVGPU_WIDTH,
	    PVGPU_HEIGHT, 4, PVGPU_FORMAT);
	iokit_entry_set_userclient(fb, darwin_pvgpu_fb.cls,
	    &darwin_pvgpu_fb_ops, NULL);
	iokit_entry_attach(fb, gpu, IOKIT_PLANE_SERVICE);

	sx_init(&pvgpu_sx, "darwin pvgpu guests");
	mtx_init(&pvgpu_host_mtx, "darwin pvgpu host", NULL, MTX_DEF);
	sx_init(&pvgpu_fb_sx, "darwin pvgpu displays");
	TIMEOUT_TASK_INIT(taskqueue_thread, &pvgpu_vsync_task, 0, pvgpu_vsync,
	    NULL);
	pvgpu_vsync_stop = false;
	host = iokit_entry_create(ENTRY_CLASSES("AppleParavirtGPUHost"),
	    "AppleParavirtGPUHost");
	iokit_entry_set_userclient(host, "AppleParavirtGPUHostUserClient",
	    &pvgpu_host_ops, NULL);
	iokit_entry_attach(host, gpu, IOKIT_PLANE_SERVICE);
}

/* After iokit_registry_reset (every connection closed): the rest goes. */
void
darwin_pvgpu_fini(void)
{

	/* no vblank left armed or running (every connection is closed) */
	sx_xlock(&pvgpu_fb_sx);
	pvgpu_vsync_stop = true;
	sx_xunlock(&pvgpu_fb_sx);
	while (taskqueue_cancel_timeout(taskqueue_thread, &pvgpu_vsync_task,
	    NULL) != 0)
		taskqueue_drain_timeout(taskqueue_thread, &pvgpu_vsync_task);
	taskqueue_drain_timeout(taskqueue_thread, &pvgpu_vsync_task);
	sx_destroy(&pvgpu_fb_sx);
	sx_destroy(&pvgpu_sx);
	mtx_destroy(&pvgpu_host_mtx);

	if (darwin_pvgpu_surface != NULL) {
		darwin_iosurface_release(darwin_pvgpu_surface);
		darwin_pvgpu_surface = NULL;
	}
}
