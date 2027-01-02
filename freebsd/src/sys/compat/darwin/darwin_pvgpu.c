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
#include <sys/sbuf.h>
#include <sys/sx.h>
#include <sys/sysctl.h>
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
 * mach_absolute_time; the same here), and one more (0); the
 * handler calls the client's (fb, count, time, that, refcon).
 * Type 7 is a swap's completion (WindowServer's, set up without an
 * exported Enable*): five args, the swap's ID and two u64 as 32-bit halves
 * (the time it went on glass here, and 0); the handler calls (fb, ID,
 * time, that, refcon).  WindowServer swaps (SwapBegin, SwapEnd, SwapWait:
 * methods 4, 5, 6) and waits for that before its next; the stub gave every
 * swap ID 0 and completed none, and it presented once.  Here a swap ends
 * on the next vblank (60 Hz), which also sends the vsyncs.
 * Type 9 (DCP reset) never fires.
 *
 * Type 1 is the display's power (args: the state, as the hot plug's), sent
 * with each new size.  IOMobileFramebuffer asks for a display's size (method
 * 8) once for each of its framebuffer objects, cuts each layer off at it
 * (kern_SwapSetLayer), and forgets it when a mode is set through that object
 * or this comes.  WindowServer sets modes through one object and shows the
 * cursor through another, for which it enables this with a callback that does
 * nothing; without it the cursor was cut off at the size the display had when
 * the cursor was first on it.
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
static void pvgpu_host_display(u_int index, uint32_t width, uint32_t height,
    uint32_t from1);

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

/*
 * The displays.  Display 0 is the built-in one ("primary"), always on at
 * PVGPU_WIDTH x PVGPU_HEIGHT.  The others are external displays, a fixed
 * number of them (IOMobileFramebuffer counts the framebuffers once, at its
 * start: DisplayPortCount), all plugged in from the start
 * (pvgpu_display_set says why) with no host window.  One is taken at a
 * size, resized or given back by sysctl compat.darwin.pvgpu_display
 * ("index width height"; width 0 gives it back): its mode list becomes
 * that size, its clients get the hot-plug notification (type 0: the state
 * as a u64 in two 32-bit halves, which IOMobileFramebuffer's handler joins
 * for the client's callback), and the host hears of it (PVGPU_HOST_DISPLAY:
 * {u32 index, width, height}) to open, resize or close the display's
 * window.  A display for each Apple window, each in a host window of its
 * own: the Apple session's agent takes them.
 *
 * How many there are is the tunable compat.darwin.pvgpu_displays (kenv,
 * read when darwin.ko loads): 1, the built-in one alone, until several
 * are proven.
 */
#define	PVGPU_DISPLAYS_MAX	16
#define	PVGPU_UNPLUGGED_WIDTH	1920	/* a display's size until it is taken */
#define	PVGPU_UNPLUGGED_HEIGHT	1080
#define	PVGPU_DISPLAY_MIN	64
#define	PVGPU_DISPLAY_MAX	8192
#define	IOMFB_NOTIFY_HOTPLUG	0
#define	IOMFB_NOTIFY_POWER	1

struct pvgpu_display {
	struct iokit_object *fb;
	struct darwin_surface *surface;	/* the layer's default surface */
	uint32_t	width, height;	/* the mode */
	bool		on;		/* plugged in */
};

static struct pvgpu_display pvgpu_displays[PVGPU_DISPLAYS_MAX];
static u_int pvgpu_ndisplays = 1;

/*
 * The cursor (see pvgpu_pointer): the display the host's pointer is in and
 * the one WindowServer's cursor is on (PVGPU_DISPLAYS_MAX: not known), and
 * the pointer's last event
 */
static struct mtx pvgpu_cursor_mtx;
static u_int pvgpu_cursor_want, pvgpu_cursor_at;
static int32_t pvgpu_cursor_x, pvgpu_cursor_y;
static uint32_t pvgpu_cursor_buttons;

struct darwin_pvgpu_conn {
	LIST_ENTRY(darwin_pvgpu_conn) link;
	struct pvgpu_display *disp;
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

/*
 * Arms the next vblank if a framebuffer wants it; pvgpu_fb_sx held.  The
 * vblanks are at the multiples of a period since boot, as a display's are
 * at fixed times: a period after whenever this ran (and up to half of one
 * late, C_PREL(1)), they slipped, and a video of 30 frames a second was
 * shown at 27.
 */
static void
pvgpu_vsync_arm(void)
{
	const sbintime_t period = SBT_1S / PVGPU_VSYNC_HZ;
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
	    (sbinuptime() / period + 1) * period, SBT_1MS / 4, C_ABSOLUTE);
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

	now = mach_abstime_now();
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
darwin_pvgpu_fb_open(void *arg, uint32_t type,
    struct proc *p __unused, void **privp)
{
	struct darwin_pvgpu_conn *pc;

	pc = malloc(sizeof(*pc), M_TEMP, M_WAITOK | M_ZERO);
	pc->disp = arg;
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
	struct pvgpu_display *d = pc->disp;
	struct darwin_surface *surface;
	uint8_t swap[IOMFB_SWAP_END - IOMFB_SWAP_FIRST + 4];
	uint32_t name;

	switch (c->selector) {
	case IOMFB_M_DISPLAY_SIZE:
		if (c->scalar_out_cnt < 2)
			break;
		sx_slock(&pvgpu_fb_sx);
		c->scalar_out[0] = d->width;
		c->scalar_out[1] = d->height;
		sx_sunlock(&pvgpu_fb_sx);
		c->scalar_out_cnt = 2;
		c->struct_out_size = 0;
		return (0);
	case IOMFB_M_DIGITAL_OUT_STATE:
		/*
		 * On, for a display plugged in.  QuartzCore polls the built-in
		 * one's every 50 us, up to a second at a time, until it isn't 0
		 * (16,000 calls in 25 s with the stub's 0).
		 */
		if (c->scalar_out_cnt < 1)
			break;
		c->scalar_out[0] = d->on;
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
		/*
		 * To the host, to show: the record's layers, then the
		 * display's index (u32).  Done on the next vblank (pvgpu_vsync).
		 */
		if (c->struct_in_size >= IOMFB_SWAP_END) {
			memcpy(swap, (const uint8_t *)c->struct_in +
			    IOMFB_SWAP_FIRST, IOMFB_SWAP_END - IOMFB_SWAP_FIRST);
			*(uint32_t *)(swap + IOMFB_SWAP_END - IOMFB_SWAP_FIRST) =
			    (uint32_t)(d - pvgpu_displays);
			pvgpu_host_swap(swap, sizeof(swap));
		}
		sx_xlock(&pvgpu_fb_sx);
		if (pc->nswaps < PVGPU_SWAPS_PENDING)
			pc->swaps[pc->nswaps++] = pc->swap_next;
		pvgpu_vsync_arm();
		sx_xunlock(&pvgpu_fb_sx);
		c->scalar_out_cnt = 0;
		c->struct_out_size = 0;
		return (0);
	case IOMFB_M_LAYER_SURFACE:
		if (c->scalar_out_cnt < 1)
			break;
		/* (held over the call: a resize replaces the surface) */
		sx_slock(&pvgpu_fb_sx);
		surface = d->surface;
		name = surface != NULL ? darwin_iosurface_port(surface) : 0;
		sx_sunlock(&pvgpu_fb_sx);
		if (surface == NULL)
			break;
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

/*
 * {Active, Total, FrontPorch, SyncWidth, BackPorch} of one direction, and
 * its rate (16.16 Hz; 0: none said).  The vertical one's is the mode's
 * refresh rate as QuartzCore reads it (as Asahi's DCP driver parses a
 * timing element): without it a mode is "0hz", and WindowServer animated the
 * built-in display at 30 frames a second, at every second vblank; on an
 * external one its update timer had no period: it spun ("Timer delayed by
 * ...", 180% CPU, a million log lines a minute) and the display got three
 * frames.
 */
static struct iokit_value *
mode_attrs(uint32_t active, uint32_t front, uint32_t sync, uint32_t back,
    uint64_t rate)
{
	struct iokit_value *d = iokit_value_dict();

	dict_num(d, "Active", active);
	dict_num(d, "FrontPorch", front);
	dict_num(d, "SyncWidth", sync);
	dict_num(d, "BackPorch", back);
	dict_num(d, "Total", active + front + sync + back);
	if (rate != 0) {
		iokit_value_dict_set(d, "SyncRate",
		    iokit_value_number(rate, 64));
		iokit_value_dict_set(d, "PreciseSyncRate",
		    iokit_value_number(rate, 64));
	}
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
	    mode_attrs(w, hfp, hsync, hbp, 0));
	iokit_value_dict_set(t, "VerticalAttributes",
	    mode_attrs(h, vfp, vsync, vbp, PVGPU_RATE));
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
 *
 * As they say their refresh rate (mode_attrs), WindowServer's default for
 * the built-in display is one pixel a point (2880x1800 points), since the
 * panel has no size on glass that it knows (its "physical size" stayed 0
 * with DisplayAttributes too).  The session's agent sets two pixels a point
 * when it starts (eclipse-darwin-display-agent's builtin_mode).
 */
static void
darwin_pvgpu_modes(struct iokit_object *fb, uint32_t width, uint32_t height)
{
	struct iokit_value *timings, *colors, *col;

	timings = iokit_value_array();
	iokit_value_array_add(timings, mode_timing(PVGPU_TIMING_ID,
	    width, 48, 32, 80, height, 3, 6, 43,
	    (width + 48 + 32 + 80) * (height + 3 + 6 + 43) * 60,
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
 * What an external display says of itself (a Mac's framebuffer has it from
 * the display's EDID): DisplayAttributes, with the product (each display
 * its own serial number, so each has its own UUID in WindowServer's
 * books), the native size in pixels and the glass's in centimetres (220
 * pixels an inch: a display to draw on at two pixels a point); Transport;
 * IOMFBUUID.
 */
static void
darwin_pvgpu_attrs(struct iokit_object *fb, u_int index, uint32_t width,
    uint32_t height)
{
	struct iokit_value *attrs, *product, *transport;
	char buf[40];

	product = iokit_value_dict();
	iokit_value_dict_set(product, "ManufacturerID",
	    iokit_value_string("ECL"));
	dict_num(product, "LegacyManufacturerID", 0x146c);	/* "ECL" */
	dict_num(product, "ProductID", 0x5647);
	dict_num(product, "SerialNumber", index);
	snprintf(buf, sizeof(buf), "ECLIPSE%04u", index);
	iokit_value_dict_set(product, "AlphanumericSerialNumber",
	    iokit_value_string(buf));
	iokit_value_dict_set(product, "ProductName",
	    iokit_value_string("Eclipse Display"));
	dict_num(product, "YearOfManufacture", 2026);
	dict_num(product, "WeekOfManufacture", 1);

	attrs = iokit_value_dict();
	iokit_value_dict_set(attrs, "ProductAttributes", product);
	dict_num(attrs, "NativeFormatHorizontalPixels", width);
	dict_num(attrs, "NativeFormatVerticalPixels", height);
	dict_num(attrs, "MaxHorizontalImageSize", howmany(width * 254, 22000));
	dict_num(attrs, "MaxVerticalImageSize", howmany(height * 254, 22000));
	dict_num(attrs, "MaximumRefreshRate", PVGPU_VSYNC_HZ);
	dict_num(attrs, "MinimumRefreshRate", PVGPU_VSYNC_HZ);
	iokit_value_dict_set(attrs, "HasHDMILegacyEDID",
	    iokit_value_bool(false));
	iokit_value_dict_set(attrs, "SupportsSuspend", iokit_value_bool(false));
	iokit_value_dict_set(attrs, "SupportsActiveOff",
	    iokit_value_bool(false));
	iokit_value_dict_set(attrs, "SupportsStandby", iokit_value_bool(false));
	dict_num(attrs, "PortID", index);
	iokit_entry_set_property(fb, "DisplayAttributes", attrs);

	transport = iokit_value_dict();
	iokit_value_dict_set(transport, "Upstream", iokit_value_string("DP"));
	iokit_value_dict_set(transport, "Downstream", iokit_value_string("DP"));
	iokit_entry_set_property(fb, "Transport", transport);

	snprintf(buf, sizeof(buf), "45434C50-5356-4750-5544-0000000000%02X",
	    index);
	iokit_entry_set_property(fb, "IOMFBUUID", iokit_value_string(buf));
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
	{ 11, 1 },		/* SupportsMultiplaneTextures (see below) */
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
#define	PVGPU_FEAT_DUAL_PLANE	0x6	/* dualPlaneTextures */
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
#define	PVGPU_T_PURGEABLE	3	/* a resource's purgeable state: below */
#define	PVGPU_T_REMOVE_CHILD	0x100	/* a heap's child resource taken out */
#define	PVGPU_T_ADD_CHILD	0x103	/* and put in: below */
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
 * Method 2 (IOGPUDeviceCreateWithOptions, before method 0): struct out, 536
 * bytes: u64 an address at 0; u32 the size of the client shared private
 * part at 8; u32 at 12; u32 the size of method 9's private output at 16
 * (after its 88 bytes); u32 a count at 20 and that many u32 offsets from
 * the address at 24.  Only the first size is given.
 *
 * With it 0, IOGPUResourceGetClientSharedPrivate returns NULL; with any
 * other value, the resource's client shared memory + 128, after its two
 * events of 64 bytes.  The driver reads a byte there without checking,
 * before the CPU reads a texture that needsSync (-getBytes:...): bit 0 says
 * that the host has newer contents, which trap 0x105 (resource ID) then
 * waits for.  It stays 0 here: the host's GPU works in the guest's memory,
 * and what it has to copy it copies back before the work counts as done.
 * With a size of 0, WebGL's readPixels killed WebKit's GPU process.
 */
#define	PVGPU_UC_DEVICE_PARAMS	2
#define	PVGPU_PARAMS_SIZE	536
#define	PVGPU_PARAMS_SHARED_PRIV 8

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
#define	PVGPU_UC_SUBMIT		29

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
#define	RES_SHARED_PRIV		128	/* the private part, to the slot's end */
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
	uint32_t	completions;	/* of them, those done */
	uint32_t	nqueued;	/* its methods the host has yet to
					   take (pvgpu_host_mtx) */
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
 *   6	an event: scalars (sequence, a command's offset in the kernel
 *	command buffer).  A command that signals: the GPU has done the work
 *	before it, the event is signalled now.  One that waits: scalar out
 *	1 if the value is reached, or will be by submissions the host has,
 *	else 0.  Signals the host doesn't name come with its complete (1).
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
	/* while pending, whose nqueued counts it, or NULL */
	struct darwin_pvgpu_accel_conn *counted;
	/*
	 * A method whose caller waits for the host (pvgpu_method_waits):
	 * the caller owns it and frees it; the host's complete only marks it
	 * answered.  PVGPU_W_* says where it is, under pvgpu_host_mtx.
	 */
	int		wait;
	/* a submission's events, in order (pvgpu_submission_events) */
	TAILQ_HEAD(, pvgpu_event) events;
};

/* a command of a submission that signals an event, or waits for one */
struct pvgpu_event {
	TAILQ_ENTRY(pvgpu_event) link;
	struct iosev	*ev;		/* referenced */
	uint64_t	value;
	uint32_t	off;		/* its place in the command buffer */
	bool		wait;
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
/* a pseudo-selector: a display's state, {u32 index, width, height} */
#define	PVGPU_HOST_DISPLAY	0x1004
#define	PVGPU_HOST_TITLE	0x1005	/* a display's window's title */
/* the part of a display its window shows, {u32 index, width, height, x, y} */
#define	PVGPU_HOST_CROP		0x1006
#define	PVGPU_HOST_HEADER	32
#define	PVGPU_HOST_PAYLOAD_MAX	(4096 - PVGPU_HOST_HEADER)
TAILQ_HEAD(pvgpu_submissions, pvgpu_submission);

/*
 * The most methods of one guest queued for the host.  With more it waits
 * (pvgpu_forward_method) until half are taken: a program that made objects
 * faster than the host could filled the kernel's memory with their messages,
 * 800 MB in six seconds, until the Apple jail's guard stopped it.
 */
#define	PVGPU_QUEUED_MAX	4096

static void
pvgpu_msg_free(struct pvgpu_submission *s)
{
	struct pvgpu_event *e;

	while ((e = TAILQ_FIRST(&s->events)) != NULL) {
		TAILQ_REMOVE(&s->events, e, link);
		darwin_iosev_drop(e->ev);
		free(e, M_TEMP);
	}
	free(s->args, M_TEMP);
	free(s, M_TEMP);
}

#define	PVGPU_HOST_WAIT		0
#define	PVGPU_HOST_COMPLETE	1
#define	PVGPU_HOST_SELECT	2
#define	PVGPU_HOST_SELECT_RES	3
#define	PVGPU_HOST_SELECT_SURFACE 4
#define	PVGPU_HOST_INPUT	5
#define	PVGPU_HOST_EVENT	6
#define	PVGPU_HOST_WAIT_MAX	1000	/* ms */

/* PVGPU_HOST_INPUT's kinds (scalar 0); darwin_hidevent.c's events */
#define	PVGPU_INPUT_POINTER	1	/* x, y (IOFixed, 0..1), buttons */
#define	PVGPU_INPUT_SCROLL	2	/* dx, dy (IOFixed; y up) */
#define	PVGPU_INPUT_KEY		3	/* usage page, usage, down */
/* the display's host window (pvgpu_window_event): */
#define	PVGPU_INPUT_FOCUS	4	/* has the keyboard */
#define	PVGPU_INPUT_CLOSE	5	/* was asked to close */
#define	PVGPU_INPUT_SIZE	6	/* was given a size: width, height */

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
	now = mach_abstime_now();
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
 * What a submission's two shmems say (seen with darwin/tests/mtlkcprobe).
 * The segment list is a chain, in the order things happen, of
 *	{u64 stamp, u32 count, u32 flags, u32 start, u32 end}: kernel
 *	commands, from start to end in the kernel command buffer (flag
 *	bit 30; the first one's start is 0, the buffer's header), and
 *	{u64 stamp, u32 count, u32 its length in bytes, segments}: GPU work;
 * bit 31 of the flags marks the last.  The kernel command buffer is {u32 ?,
 * u32 the first command's offset}, then {u32 type, u32 size, ...}; those of
 * events (darwin/tests/mtleventprobe) are 24 bytes: {type, size, u32 the
 * event's port name, u32 timeout, u64 value}.
 */
#define	PVGPU_SL_LAST		0x80000000
#define	PVGPU_SL_KERNEL		0x40000000
#define	PVGPU_SL_LEN(f)		((f) & 0x3fffffff)
#define	PVGPU_KC_SIGNAL		0x3
#define	PVGPU_KC_WAIT		0x4
#define	PVGPU_KC_SIGNAL_SCHED	0xd	/* signalled when scheduled */
#define	PVGPU_EVENTS_MAX	1024	/* of one submission */

/* The events among the kernel commands from start to end, added to s. */
static int
pvgpu_range_events(struct pvgpu_submission *s, vm_offset_t kc,
    vm_size_t size, uint32_t start, uint32_t end, u_int *np)
{
	struct pvgpu_event *e;
	struct iosev *ev;
	uint32_t c[6];

	end = MIN(end, size);
	while (start < end && end - start >= sizeof(c)) {
		if (copyin((void *)(kc + start), c, sizeof(c)) != 0)
			return (EFAULT);
		if (c[0] == 0 || c[1] < 8 || c[1] > end - start)
			return (EINVAL);
		if ((c[0] == PVGPU_KC_SIGNAL || c[0] == PVGPU_KC_WAIT ||
		    c[0] == PVGPU_KC_SIGNAL_SCHED) && c[1] >= sizeof(c)) {
			if (++*np > PVGPU_EVENTS_MAX)
				return (E2BIG);
			if ((ev = darwin_iosev_hold(c[2])) == NULL) {
				/* let go already: nobody to tell */
				start += c[1];
				continue;
			}
			e = malloc(sizeof(*e), M_TEMP, M_WAITOK | M_ZERO);
			e->ev = ev;
			e->value = c[4] | (uint64_t)c[5] << 32;
			e->off = start;
			e->wait = c[0] == PVGPU_KC_WAIT;
			TAILQ_INSERT_TAIL(&s->events, e, link);
		}
		start += c[1];
	}
	return (0);
}

/*
 * The events submission s (its shmem IDs first in its arguments) signals
 * and waits for, from the submitting process: each is held until s is done.
 * WebGL in Safari learned from such a signal that a picture was finished;
 * none came, and Safari killed its GPU process, then every page.
 */
static void
pvgpu_submission_events(struct darwin_pvgpu_accel_conn *ac,
    struct pvgpu_submission *s, const uint8_t *args)
{
	struct pvgpu_shm *m;
	vm_offset_t addr[2] = { 0, 0 };
	vm_size_t size[2] = { 0, 0 };
	uint32_t r[6], first, off = 0, len;
	u_int i, n = 0;
	int error;

	sx_slock(&ac->lock);
	LIST_FOREACH(m, &ac->shms, link)
		for (i = 0; i < 2; i++)
			if (m->id == ((const uint32_t *)args)[i]) {
				addr[i] = m->uaddr;
				size[i] = m->size;
			}
	sx_sunlock(&ac->lock);
	if (addr[0] == 0 || addr[1] == 0 || size[0] < 8)
		return;
	if ((error = copyin((void *)(addr[0] + 4), &first, 4)) != 0)
		return;
	for (;;) {
		if (size[1] < sizeof(r) || off > size[1] - sizeof(r)) {
			error = EINVAL;
			break;
		}
		if ((error = copyin((void *)(addr[1] + off), r,
		    sizeof(r))) != 0)
			break;
		if ((r[3] & PVGPU_SL_KERNEL) != 0) {
			len = sizeof(r);
			if ((error = pvgpu_range_events(s, addr[0], size[0],
			    MAX(r[4], first), r[5], &n)) != 0)
				break;
		} else
			len = PVGPU_SL_LEN(r[3]);
		if ((r[3] & PVGPU_SL_LAST) != 0)
			break;
		if (len < 16 || len > size[1]) {
			error = EINVAL;
			break;
		}
		off += len;
	}
	if (error != 0)
		darwin_log("darwin: AppleParavirtGPU: pid %d: a command buffer's "
		    "events not understood (error %d, %u found)\n", ac->pid,
		    error, n);
}

/* s is done: the events it signals that weren't yet, in order. */
static void
pvgpu_events_signal(struct pvgpu_submission *s)
{
	struct pvgpu_event *e;

	TAILQ_FOREACH(e, &s->events, link)
		if (!e->wait)
			darwin_iosev_gpu_signal(e->ev, e->value);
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

	pvgpu_events_signal(s);
	sx_slock(&pvgpu_sx);
	LIST_FOREACH(ac, &pvgpu_guests, link)
		if (ac->gid == s->gid)
			break;
	if (ac != NULL) {
		sx_xlock(&ac->lock);
		if (s->kind == PVGPU_MSG_SUBMIT)
			ac->completions++;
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
	case PVGPU_T_ADD_CHILD:
	case PVGPU_T_REMOVE_CHILD:
		/*
		 * A heap's buffer (a resource of its own, with its own
		 * memory here) put in the heap's resource and taken out:
		 * {child, parent, offset, length} (WindowServer: resource 1,
		 * 4096 bytes, in resource 2; 0x68 in 0x39 at 0, 20 MB).
		 * Refused, the driver dropped the buffer ("Failed to add
		 * child resource for heap buffer", in iconservicesagent among
		 * others).  The child keeps its own memory, which is what the
		 * host uses.
		 */
		return (0);
	case PVGPU_T_PURGEABLE: {
		/*
		 * {resource, new state, where the old one goes}: Metal's
		 * setPurgeableState (2 non-volatile, 3 volatile; WindowServer's
		 * texture cache marks its idle textures volatile and back).
		 * Nothing here is ever purged: the old state is non-volatile.
		 */
		uint32_t old = 2;		/* MTLPurgeableStateNonVolatile */

		if (args[2] == 0)
			return (0);
		if (copyout(&old, (void *)(uintptr_t)args[2], sizeof(old)) != 0)
			return (0xe00002c2);	/* kIOReturnBadArgument */
		return (0);
	}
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
#define	PVGPU_SUBMIT_COUNT_MAX	4096	/* command buffers at once */
#define	PVGPU_SUBMIT_SCHEDULED	0x10
#define	PVGPU_SUBMIT_COMPLETED	0x18
#define	PVGPU_COMPLETION_SIZE	40

/* One command buffer for queue qid: its arguments sub, size bytes. */
static int
pvgpu_submit_one(struct darwin_pvgpu_accel_conn *ac, uint32_t qid,
    const uint8_t *sub, uint32_t size, uint32_t *stampp)
{
	struct pvgpu_submission *s;
	struct pvgpu_cq *q;
	uint64_t blocks[2];
	uint32_t nq;

	memcpy(&blocks[0], sub + PVGPU_SUBMIT_SCHEDULED, 8);
	memcpy(&blocks[1], sub + PVGPU_SUBMIT_COMPLETED, 8);
	s = malloc(sizeof(*s), M_TEMP, M_WAITOK | M_ZERO);
	s->args = malloc(size, M_TEMP, M_WAITOK);
	TAILQ_INIT(&s->events);
	pvgpu_submission_events(ac, s, sub);
	sx_xlock(&ac->lock);
	LIST_FOREACH(q, &ac->cqs, link)
		if (q->id == qid)
			break;
	if (q == NULL || q->nq == 0) {
		sx_xunlock(&ac->lock);
		pvgpu_msg_free(s);
		return (0xe00002c2);
	}
	nq = q->nq;
	*stampp = ++ac->submits;
	/* a host runs it, or it completes now */
	mtx_lock(&pvgpu_host_mtx);
	if (pvgpu_host_attached) {
		s->seq = ++pvgpu_host_seq;
		s->gid = ac->gid;
		s->pid = ac->pid;
		s->kind = PVGPU_MSG_SUBMIT;
		s->queue = qid;
		s->nq = nq;
		s->argsize = size;
		memcpy(s->args, sub, size);
		s->blocks[1] = blocks[1];
		TAILQ_INSERT_TAIL(&pvgpu_pending, s, link);
		wakeup(&pvgpu_pending);
		s = NULL;
	}
	mtx_unlock(&pvgpu_host_mtx);
	if (s == NULL) {
		/*
		 * It is scheduled: the host runs all in this order, so what
		 * comes after it sees what it did.  Told only when it was
		 * done, CoreAnimation and WebGL, which wait for this after
		 * each piece of work (waitUntilScheduled), waited for the
		 * GPU each time.  (The completion needs ac->lock: it can't
		 * come before this.)
		 */
		blocks[1] = 0;
		(void)pvgpu_post(ac, nq, blocks, 0);
	}
	if (s != NULL) {
		pvgpu_events_signal(s);
		(void)pvgpu_post(ac, nq, blocks, 0);
		pvgpu_msg_free(s);
	}
	sx_xunlock(&ac->lock);
	return (0);
}

static int
darwin_pvgpu_submit(struct darwin_pvgpu_accel_conn *ac, const uint64_t *args)
{
	uint8_t sub[PVGPU_SUBMIT_MAX];
	uint32_t stamp;
	int kr;

	if (args[1] < PVGPU_SUBMIT_COMPLETED + 8 || args[1] > PVGPU_SUBMIT_MAX ||
	    copyin((void *)(uintptr_t)args[2], sub, args[1]) != 0)
		return (0xe00002c2);		/* kIOReturnBadArgument */
	if ((kr = pvgpu_submit_one(ac, (uint32_t)args[0], sub,
	    (uint32_t)args[1], &stamp)) != 0)
		return (kr);
	if (args[3] != 0)
		(void)copyout(&stamp, (void *)(uintptr_t)args[3],
		    sizeof(stamp));
	return (0);
}

/*
 * Method 29, the same for several command buffers at once: scalars {queue
 * ID, a u32 not looked at, their count, the size of each one's arguments},
 * struct in the arguments one after another; scalar out as trap 0's u32.
 * IOGPU uses it when more than one is ready, as when they were enqueued in
 * another order than committed.  Unknown here at first, such command buffers
 * were never done: WebGL in Safari waited for them for ever.
 */
static int
darwin_pvgpu_submit_many(struct darwin_pvgpu_accel_conn *ac,
    struct iokit_call *c)
{
	const uint8_t *subs = c->struct_in;
	uint8_t *ool = NULL;
	uint64_t i, n, size;
	uint32_t stamp = 0;
	int kr = 0;

	if (c->scalar_in_cnt < 4)
		return (0xe00002c2);		/* kIOReturnBadArgument */
	n = c->scalar_in[2];
	size = c->scalar_in[3];
	if (size < PVGPU_SUBMIT_COMPLETED + 8 || size > PVGPU_SUBMIT_MAX ||
	    n == 0 || n > PVGPU_SUBMIT_COUNT_MAX)
		return (0xe00002c2);
	if (n * size > c->struct_in_size) {
		/* more than 4096 bytes come out of line */
		if (n * size > c->ool_in_size)
			return (0xe00002c2);
		ool = malloc(n * size, M_TEMP, M_WAITOK);
		if (copyin((void *)(uintptr_t)c->ool_in, ool, n * size) != 0) {
			free(ool, M_TEMP);
			return (0xe00002c2);
		}
		subs = ool;
	}
	for (i = 0; i < n && kr == 0; i++)
		kr = pvgpu_submit_one(ac, (uint32_t)c->scalar_in[0],
		    subs + i * size, (uint32_t)size, &stamp);
	free(ool, M_TEMP);
	if (kr != 0)
		return (kr);
	if (c->scalar_out_cnt >= 1) {
		c->scalar_out[0] = stamp;
		c->scalar_out_cnt = 1;
	}
	c->struct_out_size = 0;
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
 *
 * The host compiles one shader at a time, so an answer can wait for several:
 * CoreAnimation's largest alone took it 15 s once.  The wait can be long, as
 * it ends when the host does or the caller is signalled.
 */
#define	PVGPU_UC_COMPUTE_PIPELINE	0x10a
#define	PVGPU_METHOD_WAIT	60	/* s: a host that never answers */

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
	/* too many queued: wait.  A signal ends the wait, not the method,
	 * which the host needs: it is queued past the limit.  (ac stays: the
	 * call holds its connection, which closes with the last reference) */
	mtx_lock(&pvgpu_host_mtx);
	if (ac->nqueued >= PVGPU_QUEUED_MAX)
		while (pvgpu_host_attached && error == 0 &&
		    ac->nqueued > PVGPU_QUEUED_MAX / 2)
			error = msleep(&ac->nqueued, &pvgpu_host_mtx, PCATCH,
			    "pvgpuq", 0);
	mtx_unlock(&pvgpu_host_mtx);
	error = 0;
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
	if (s->wait == PVGPU_W_NONE) {
		s->counted = ac;
		ac->nqueued++;
	}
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
	/*
	 * The memory first, without the lock: zeroing it takes a while, and
	 * finding it may wait for memory, which the host's report of a frame
	 * done (pvgpu_finish) then waited for too.
	 */
	if (size != 0) {
		r = malloc(sizeof(*r), M_TEMP, M_WAITOK | M_ZERO);
		/* in 16K blocks: the host's GPU uses it in place */
		r->size = roundup2(size, DARWIN_GPU_PAGE);
		r->type = type;
		r->obj = vm_pager_allocate(OBJT_PHYS, NULL, r->size,
		    VM_PROT_DEFAULT, 0, NULL);
		if (r->obj == NULL || darwin_gpu_pages(r->obj, r->size) != 0) {
			if (r->obj != NULL)
				vm_object_deallocate(r->obj);
			free(r, M_TEMP);
			return (0xe00002bd);	/* kIOReturnNoMemory */
		}
	}
	sx_xlock(&ac->lock);
	if (ac->shared == 0 ||
	    ac->shared_used + RES_SHARED_SLOT > RES_SHARED_REGION) {
		/* the old region stays mapped: its slots are in use */
		if ((kr = pvgpu_anon_map(ac, RES_SHARED_REGION,
		    &shared)) != 0) {
			sx_xunlock(&ac->lock);
			if (r != NULL) {
				vm_object_deallocate(r->obj);
				free(r, M_TEMP);
			}
			return (kr);
		}
		ac->shared = shared;
		ac->shared_used = 0;
	}
	shared = ac->shared + ac->shared_used;
	ac->shared_used += RES_SHARED_SLOT;
	/* a failure past here wastes the slot, nothing else */
	if (r != NULL) {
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
/*
 * Remove the resource's mapping at [uaddr, uaddr + size) if it is still
 * all there: one entry of obj from its start.  Once the client has unmapped
 * the range itself, the range may hold something else, so it must not be
 * removed by address alone.  WindowServer died of that (2026-12-17): a
 * resource's old range, by then reused for CoreAnimation's CPU-drawn images
 * (client ranges), was removed under VideoToolbox while it converted them
 * for AppKit's window snapshots (About Safari, then Quit).
 */
static void
pvgpu_res_unmap(struct darwin_pvgpu_accel_conn *ac, uint32_t id,
    vm_offset_t uaddr, vm_size_t size, vm_object_t obj)
{
	static struct timeval lastlog;
	static int curlog;
	vm_map_t map = &ac->vm->vm_map;
	vm_map_entry_t entry;
	vm_offset_t start = 0, end = 0;
	vm_object_t eobj = NULL;
	bool ours, found;

	vm_map_lock(map);
	found = vm_map_lookup_entry(map, uaddr, &entry);
	if (found) {
		start = entry->start;
		end = entry->end;
		if ((entry->eflags & MAP_ENTRY_IS_SUB_MAP) == 0)
			eobj = entry->object.vm_object;
	}
	ours = found && start == uaddr && end == uaddr + size && eobj == obj &&
	    entry->offset == 0;
	if (ours)
		(void)vm_map_delete(map, uaddr, uaddr + size);
	vm_map_unlock(map);
	if (!ours && ppsratecheck(&lastlog, &curlog, 1))
		darwin_log("darwin: AppleParavirtGPU: pid %d resource %u: its "
		    "mapping %#lx-%#lx is no longer all there (%s %#lx-%#lx); "
		    "left alone\n", ac->pid, id, (u_long)uaddr,
		    (u_long)(uaddr + size), found ? (eobj == obj ?
		    "partly, now" : "another mapping at") : "nothing at",
		    (u_long)start, (u_long)end);
}

static int
darwin_pvgpu_delete_resource(struct darwin_pvgpu_accel_conn *ac, uint32_t id)
{
	struct pvgpu_submission *s;
	struct pvgpu_res *r;
	vm_offset_t uaddr = 0;
	vm_size_t size = 0;
	vm_object_t obj = NULL;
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
		if (uaddr != 0) {
			obj = r->obj;
			vm_object_reference(obj);
		}
	}
	sx_xunlock(&ac->lock);
	if (id == 0 || id > known)
		return (0xe00002c2);		/* kIOReturnBadArgument */
	/* the opener's own mapping (pvgpu_obj_map), if it is the caller */
	if (uaddr != 0 && curproc->p_vmspace == ac->vm)
		pvgpu_res_unmap(ac, id, uaddr, size, obj);
	if (obj != NULL)
		vm_object_deallocate(obj);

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
 * One of darwin.ko's own messages to the host (a pseudo-selector and its
 * payload), in its place among the guests' work; nothing without a host.
 */
static void
pvgpu_host_msg(uint32_t what, const void *data, uint32_t len)
{
	struct pvgpu_submission *s;

	if (!atomic_load_bool(&pvgpu_host_attached))
		return;
	s = malloc(sizeof(*s), M_TEMP, M_WAITOK | M_ZERO);
	s->args = malloc(len, M_TEMP, M_WAITOK);
	memcpy(s->args, data, len);
	s->argsize = len;
	s->kind = PVGPU_MSG_METHOD;
	s->queue = what;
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

/*
 * A display swap, to the host (PVGPU_HOST_SWAP): it shows the layers'
 * surfaces once the GPU work submitted before is done.  The swap completes
 * on the vblank, host or no host.
 */
static void
pvgpu_host_swap(const uint8_t *rec, uint32_t len)
{

	pvgpu_host_msg(PVGPU_HOST_SWAP, rec, len);
}

/*
 * A display plugged in or resized (its size), or unplugged (0 x 0); from1,
 * if not 0, is 1 + the display whose host window it is to take.
 */
static void
pvgpu_host_display(u_int index, uint32_t width, uint32_t height,
    uint32_t from1)
{
	uint32_t msg[4] = { index, width, height, from1 };

	pvgpu_host_msg(PVGPU_HOST_DISPLAY, msg, sizeof(msg));
}

/*
 * Display index taken at width x height, for a window of the Apple
 * session's: the display at that size and a host window for it; or (width
 * 0) given back: its host window closed.  The built-in display's host
 * window is only opened and closed.  A new size takes a new default
 * surface and is told as a hot plug of the display there already; its
 * clients then read its state (25) and its modes again.
 *
 * The other displays stay plugged in from the start, taken or not.  One
 * plugged in after WindowServer started came into the desktop but never
 * had a menu bar (WindowServer's own "Menubar" window, one a display: only
 * the displays it started with had it, a new size kept it, and unplugging
 * and plugging one in lost it).
 *
 * The mode WindowServer then puts the display in is its own choice, and
 * often not the one of two pixels a point at the new size (checked with
 * dispprobe's "modes"): the session's agent sets that one
 * (CGDisplaySetDisplayMode).  WindowServer has it only for a display of
 * some size: 1600x1200 and 1920x1080 pixels had it, 1742x1016 and
 * 1600x1000 didn't (a blurred mode of half the pixels instead), and
 * displays of 1280x800 and smaller never came into the desktop at all.
 * The agent asks for no display that small.
 *
 * from1, if not 0, is 1 + a display whose host window this one is to take
 * instead of a new one (the host does, if that one has a window and this
 * one hasn't): the first Apple window's display takes the built-in
 * display's, which showed the start up, so no window closes and another
 * opens.
 */
static int
pvgpu_display_set(u_int index, uint32_t width, uint32_t height,
    uint32_t from1)
{
	struct pvgpu_display *d;
	struct darwin_pvgpu_conn *pc;
	struct darwin_surface *surface = NULL, *old = NULL;
	uint64_t args[2];

	if (index >= pvgpu_ndisplays)
		return (ENXIO);
	d = &pvgpu_displays[index];
	if (from1 > pvgpu_ndisplays || from1 == index + 1)
		return (EINVAL);
	if (index == 0 || width == 0) {
		pvgpu_host_display(index, width != 0 ? d->width : 0,
		    width != 0 ? d->height : 0, 0);
		return (0);
	}
	if (width < PVGPU_DISPLAY_MIN || width > PVGPU_DISPLAY_MAX ||
	    height < PVGPU_DISPLAY_MIN || height > PVGPU_DISPLAY_MAX)
		return (EINVAL);
	if (d->width == width && d->height == height) {
		pvgpu_host_display(index, width, height, from1);
		return (0);
	}
	surface = darwin_iosurface_create_kernel(width, height, 4,
	    PVGPU_FORMAT);
	if (surface == NULL)
		return (ENOMEM);
	/* (the registry's lock isn't taken under pvgpu_fb_sx) */
	darwin_pvgpu_modes(d->fb, width, height);
	darwin_pvgpu_attrs(d->fb, index, width, height);
	sx_xlock(&pvgpu_fb_sx);
	old = d->surface;
	d->surface = surface;
	d->width = width;
	d->height = height;
	args[0] = 1;
	args[1] = 0;
	LIST_FOREACH(pc, &pvgpu_fbs, link)
		if (pc->disp == d) {
			pvgpu_fb_notify(pc, IOMFB_NOTIFY_POWER, args, 2);
			pvgpu_fb_notify(pc, IOMFB_NOTIFY_HOTPLUG, args, 2);
		}
	sx_xunlock(&pvgpu_fb_sx);
	if (old != NULL)
		darwin_iosurface_release(old);
	darwin_log("darwin: pvgpu: display %u is %ux%u\n", index, width,
	    height);
	pvgpu_host_display(index, width, height, from1);
	return (0);
}

/*
 * compat.darwin.pvgpu_display: "index width height [from]", see
 * pvgpu_display_set (from: the display whose host window to take).  For
 * the Apple jail too: the session's agent takes a display for each window
 * there and gives it back when the window closes.
 */
static int
pvgpu_display_sysctl(SYSCTL_HANDLER_ARGS)
{
	char buf[64];
	u_int index, width, height, from;
	int error, n;

	buf[0] = '\0';
	error = sysctl_handle_string(oidp, buf, sizeof(buf), req);
	if (error != 0 || req->newptr == NULL)
		return (error);
	height = 0;
	if ((n = sscanf(buf, "%u %u %u %u", &index, &width, &height,
	    &from)) < 2)
		return (EINVAL);
	return (pvgpu_display_set(index, width, height, n == 4 ? from + 1 :
	    0));
}

SYSCTL_DECL(_compat_darwin);
SYSCTL_PROC(_compat_darwin, OID_AUTO, pvgpu_display,
    CTLTYPE_STRING | CTLFLAG_WR | CTLFLAG_ANYBODY | CTLFLAG_PRISON |
    CTLFLAG_MPSAFE, NULL, 0, pvgpu_display_sysctl, "A",
    "Plug in, resize or unplug an Apple display: \"index width height\"");

/*
 * compat.darwin.pvgpu_title: "index title": the title for a display's host
 * window (the agent: its Apple window's), told to the host
 * (PVGPU_HOST_TITLE: {u32 index, then the title and its NUL}).
 */
static int
pvgpu_title_sysctl(SYSCTL_HANDLER_ARGS)
{
	struct {
		uint32_t index;
		char title[256];
	} msg;
	char buf[280], *p;
	int error;

	buf[0] = '\0';
	error = sysctl_handle_string(oidp, buf, sizeof(buf), req);
	if (error != 0 || req->newptr == NULL)
		return (error);
	msg.index = strtoul(buf, &p, 10);
	if (p == buf || *p != ' ' || msg.index >= pvgpu_ndisplays)
		return (EINVAL);
	strlcpy(msg.title, p + 1, sizeof(msg.title));
	pvgpu_host_msg(PVGPU_HOST_TITLE, &msg, sizeof(msg.index) +
	    strlen(msg.title) + 1);
	return (0);
}

SYSCTL_PROC(_compat_darwin, OID_AUTO, pvgpu_title,
    CTLTYPE_STRING | CTLFLAG_WR | CTLFLAG_ANYBODY | CTLFLAG_PRISON |
    CTLFLAG_MPSAFE, NULL, 0, pvgpu_title_sysctl, "A",
    "The title of an Apple display's host window: \"index title\"");

/*
 * compat.darwin.pvgpu_crop: "index width height [x y]": the host window of
 * a display shows only its width x height pixels from x, y (the top left
 * if not given), at that size (the agent: an Apple window of a fixed size,
 * smaller than its display, with the menu bar above it or, for an
 * application without one, alone); "index 0 0", all of it.  Told to the
 * host (PVGPU_HOST_CROP).
 */
static int
pvgpu_crop_sysctl(SYSCTL_HANDLER_ARGS)
{
	uint32_t msg[5];
	char buf[64], *p, *q;
	int error, i;

	buf[0] = '\0';
	error = sysctl_handle_string(oidp, buf, sizeof(buf), req);
	if (error != 0 || req->newptr == NULL)
		return (error);
	memset(msg, 0, sizeof(msg));
	p = buf;
	for (i = 0; i < 5; i++) {
		msg[i] = strtoul(p, &q, 10);
		if (q == p)
			break;
		p = q;
	}
	if ((i != 3 && i != 5) || msg[0] >= pvgpu_ndisplays ||
	    msg[1] > 16384 || msg[2] > 16384 || msg[3] > 16384 ||
	    msg[4] > 16384 || (msg[1] == 0) != (msg[2] == 0))
		return (EINVAL);
	pvgpu_host_msg(PVGPU_HOST_CROP, msg, sizeof(msg));
	return (0);
}

SYSCTL_PROC(_compat_darwin, OID_AUTO, pvgpu_crop,
    CTLTYPE_STRING | CTLFLAG_WR | CTLFLAG_ANYBODY | CTLFLAG_PRISON |
    CTLFLAG_MPSAFE, NULL, 0, pvgpu_crop_sysctl, "A",
    "The part of an Apple display its host window shows: "
    "\"index width height [x y]\" (0 0: all)");

/*
 * The pointer in a display's window, at x, y (IOFixed, 0..1 across that
 * display).  WindowServer takes the pointer device's 0..1 as across the
 * display its cursor is on (checked with compat.darwin.pvgpu_pointer and a
 * probe reading the cursor's place: on the built-in display 0.5, 0.5 is
 * its middle, values outside 0..1 stop at its edges, and after the cursor
 * is warped to another display the same 0.5, 0.5 is that one's middle).
 * A mouse's relative moves could cross to another display, but they are
 * accelerated, not a place.  So the cursor has to be taken to the display
 * whose window the host's pointer came into, and that is the Apple
 * session's agent's work (CGWarpMouseCursorPosition, which anyone in the
 * session may call):
 *
 * sysctl compat.darwin.pvgpu_cursor, for a process in the jail too.
 * Read: "want at x y": the display the host's pointer is in, the display
 * the cursor is on as far as darwin.ko knows, and the place wanted on the
 * first (thousandths of it); the read waits up to a second for the two to
 * differ.  Write "N": the cursor is on display N now.
 *
 * While the two differ the pointer's events are kept back (the last one
 * is sent when the cursor arrives): they would move the cursor on the
 * wrong display.  With one display, or the pointer staying in one window,
 * nothing is kept back and no agent is needed.
 */
static void
pvgpu_pointer(u_int index, int32_t x, int32_t y, uint32_t buttons)
{
	bool there;

	if (index >= pvgpu_ndisplays)
		index = 0;
	mtx_lock(&pvgpu_cursor_mtx);
	pvgpu_cursor_x = x;
	pvgpu_cursor_y = y;
	pvgpu_cursor_buttons = buttons;
	if (pvgpu_cursor_want != index) {
		pvgpu_cursor_want = index;
		wakeup(&pvgpu_cursor_want);
	}
	there = pvgpu_cursor_at == index;
	mtx_unlock(&pvgpu_cursor_mtx);
	if (there)
		darwin_hidevent_pointer(x, y, buttons);
}

/*
 * What the host's windows ask of the displays' windows, for the agent too
 * (the same read; under pvgpu_cursor_mtx): the display whose host window
 * has the keyboard, those whose host window was asked to close, and the
 * sizes host windows were given (pixels).  The read's line goes on
 * " focus closemask" and an " index:WIDTHxHEIGHT" for each new size; a
 * close and a size are told once.
 */
static u_int pvgpu_win_focus, pvgpu_win_focus_told;
static uint32_t pvgpu_win_close, pvgpu_win_sized;
static uint32_t pvgpu_win_w[PVGPU_DISPLAYS_MAX], pvgpu_win_h[PVGPU_DISPLAYS_MAX];

static void
pvgpu_window_event(u_int index, uint64_t kind, uint32_t w, uint32_t h)
{

	if (index >= pvgpu_ndisplays)
		return;
	mtx_lock(&pvgpu_cursor_mtx);
	switch (kind) {
	case PVGPU_INPUT_FOCUS:
		pvgpu_win_focus = index;
		break;
	case PVGPU_INPUT_CLOSE:
		pvgpu_win_close |= 1u << index;
		break;
	case PVGPU_INPUT_SIZE:
		pvgpu_win_w[index] = w;
		pvgpu_win_h[index] = h;
		pvgpu_win_sized |= 1u << index;
		break;
	}
	wakeup(&pvgpu_cursor_want);
	mtx_unlock(&pvgpu_cursor_mtx);
}

static int
pvgpu_cursor_sysctl(SYSCTL_HANDLER_ARGS)
{
	char buf[512];
	u_int at, buttons = 0, i;
	int error, x = 0, y = 0;
	size_t n;
	bool send = false;

	mtx_lock(&pvgpu_cursor_mtx);
	if (req->oldptr != NULL && req->newptr == NULL &&
	    pvgpu_cursor_want == pvgpu_cursor_at && pvgpu_win_close == 0 &&
	    pvgpu_win_sized == 0 && pvgpu_win_focus == pvgpu_win_focus_told)
		(void)msleep(&pvgpu_cursor_want, &pvgpu_cursor_mtx, PCATCH,
		    "pvcurs", hz);
	n = snprintf(buf, sizeof(buf), "%u %u %d %d %u %#x", pvgpu_cursor_want,
	    pvgpu_cursor_at, (int)((int64_t)pvgpu_cursor_x * 1000 / 65536),
	    (int)((int64_t)pvgpu_cursor_y * 1000 / 65536), pvgpu_win_focus,
	    pvgpu_win_close);
	for (i = 0; i < PVGPU_DISPLAYS_MAX; i++)
		if ((pvgpu_win_sized & (1u << i)) != 0 && n < sizeof(buf))
			n += snprintf(buf + n, sizeof(buf) - n, " %u:%ux%u", i,
			    pvgpu_win_w[i], pvgpu_win_h[i]);
	if (req->oldptr != NULL && req->newptr == NULL) {
		pvgpu_win_close = pvgpu_win_sized = 0;
		pvgpu_win_focus_told = pvgpu_win_focus;
	}
	mtx_unlock(&pvgpu_cursor_mtx);
	error = sysctl_handle_string(oidp, buf, sizeof(buf), req);
	if (error != 0 || req->newptr == NULL)
		return (error);
	if (sscanf(buf, "%u", &at) != 1 || at >= pvgpu_ndisplays)
		return (EINVAL);
	mtx_lock(&pvgpu_cursor_mtx);
	pvgpu_cursor_at = at;
	if (pvgpu_cursor_want == at) {
		/* the place the host's pointer has got to meanwhile */
		send = true;
		x = pvgpu_cursor_x;
		y = pvgpu_cursor_y;
		buttons = pvgpu_cursor_buttons;
	}
	mtx_unlock(&pvgpu_cursor_mtx);
	if (send)
		darwin_hidevent_pointer(x, y, buttons);
	return (0);
}

SYSCTL_PROC(_compat_darwin, OID_AUTO, pvgpu_cursor,
    CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_PRISON |
    CTLFLAG_MPSAFE, NULL, 0, pvgpu_cursor_sysctl, "A",
    "The Apple display the pointer is wanted on and the one it is on");

/*
 * compat.darwin.pvgpu_status: each display's state and mode, and each of
 * its clients' swaps and vblanks so far and which notification types it
 * enabled and gave a port for (bit per type).
 */
static int
pvgpu_status_sysctl(SYSCTL_HANDLER_ARGS)
{
	struct sbuf sb;
	struct pvgpu_display *d;
	struct darwin_pvgpu_conn *pc;
	struct darwin_pvgpu_accel_conn *ac;
	struct pvgpu_shm *m;
	u_int enabled, i, ports, t;
	int error;

	sbuf_new_for_sysctl(&sb, NULL, 1024, req);
	sx_slock(&pvgpu_fb_sx);
	for (i = 0; i < pvgpu_ndisplays; i++) {
		d = &pvgpu_displays[i];
		sbuf_printf(&sb, "\n%u: %s %ux%u", i, d->on ? "on" : "off",
		    d->width, d->height);
		LIST_FOREACH(pc, &pvgpu_fbs, link) {
			if (pc->disp != d)
				continue;
			enabled = ports = 0;
			for (t = 0; t < IOMFB_NOTIFY_TYPES; t++) {
				if (pc->callout[t] != 0)
					enabled |= 1u << t;
				if (pc->ports[t] != NULL)
					ports |= 1u << t;
			}
			sbuf_printf(&sb, "\n   client: %u swaps (%u pending), "
			    "%ju vblanks, enabled %#x, ports %#x",
			    pc->swap_next, pc->nswaps,
			    (uintmax_t)pc->vsync_count, enabled, ports);
		}
	}
	sx_sunlock(&pvgpu_fb_sx);
	/* the GPU's clients: work handed over and done, and what of their
	 * notification queues they haven't read */
	sx_slock(&pvgpu_sx);
	LIST_FOREACH(ac, &pvgpu_guests, link) {
		sx_slock(&ac->lock);
		sbuf_printf(&sb, "\nguest %u pid %d: %u submitted, %u done",
		    ac->gid, ac->pid, ac->submits, ac->completions);
		LIST_FOREACH(m, &ac->shms, link) {
			const volatile uint32_t *h =
			    (const volatile uint32_t *)m->kva;

			if (m->dataqueue && h[1] != h[2])
				sbuf_printf(&sb, "; queue %u not read: head %u "
				    "tail %u", m->id, h[1], h[2]);
		}
		sx_sunlock(&ac->lock);
	}
	sx_sunlock(&pvgpu_sx);
	error = sbuf_finish(&sb);
	sbuf_delete(&sb);
	return (error);
}

SYSCTL_PROC(_compat_darwin, OID_AUTO, pvgpu_status,
    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_MPSAFE, NULL, 0,
    pvgpu_status_sysctl, "A", "The Apple displays, their clients and the GPU's");

/*
 * compat.darwin.pvgpu_pointer: "index x y buttons" with x, y in
 * thousandths of the display: the pointer put there, as the host's window
 * would (a test without a hand on the mouse).
 */
static int
pvgpu_pointer_sysctl(SYSCTL_HANDLER_ARGS)
{
	char buf[64];
	u_int index, buttons;
	int error, x, y;

	if (jailed(req->td->td_ucred))
		return (EPERM);
	buf[0] = '\0';
	error = sysctl_handle_string(oidp, buf, sizeof(buf), req);
	if (error != 0 || req->newptr == NULL)
		return (error);
	buttons = 0;
	if (sscanf(buf, "%u %d %d %u", &index, &x, &y, &buttons) < 3 ||
	    x < -100000 || x > 100000 || y < -100000 || y > 100000)
		return (EINVAL);
	pvgpu_pointer(index, x * 65536 / 1000, y * 65536 / 1000, buttons);
	return (0);
}

SYSCTL_PROC(_compat_darwin, OID_AUTO, pvgpu_pointer,
    CTLTYPE_STRING | CTLFLAG_WR | CTLFLAG_MPSAFE, NULL, 0,
    pvgpu_pointer_sysctl, "A",
    "Put the Apple pointer on a display: \"index x y buttons\" (x, y 0..1000)");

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
	case PVGPU_UC_DEVICE_PARAMS:
		if (c->struct_out_size < PVGPU_PARAMS_SIZE)
			break;
		out = c->struct_out;
		memset(out, 0, PVGPU_PARAMS_SIZE);
		*(uint32_t *)(out + PVGPU_PARAMS_SHARED_PRIV) =
		    RES_SHARED_SLOT - RES_SHARED_PRIV;
		c->struct_out_size = PVGPU_PARAMS_SIZE;
		c->scalar_out_cnt = 0;
		return (0);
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
	case PVGPU_UC_SUBMIT:
		return (darwin_pvgpu_submit_many(ac, c));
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
		 * 32 bits; darwin-display-host's texture_descriptor2).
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
		 * textures are operations 0x15 and 0x38 (darwin-display-host).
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
		/*
		 * dualPlaneTextures, with the device info's
		 * SupportsMultiplaneTextures: -[AppleParavirtDevice
		 * supportsNonPrivateDepthStencilTextures] (the only reader
		 * of either) is yes only with both.  Without it a depth or
		 * stencil texture of shared storage fails Metal's validation
		 * and the process aborts: replayd's Portrait
		 * (-[PTEffectRenderer createVfxTextures:], Depth32Float_
		 * Stencil8, shared, at launch), every 10 s.
		 */
		out[PVGPU_DEVINFO_SIZE + PVGPU_FEAT_DUAL_PLANE] = 1;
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
		} else if (s->counted != NULL) {
			s->counted->nqueued = 0;
			wakeup(&s->counted->nqueued);
			s->counted = NULL;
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
	if (s->counted != NULL) {
		if (--s->counted->nqueued == PVGPU_QUEUED_MAX / 2)
			wakeup(&s->counted->nqueued);
		s->counted = NULL;
	}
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
 * How long a CPU waits for the GPU, in ticks.  The caller's own work it
 * waits for as a Mac does, until it is done; the limit is for a host that
 * hangs.  Half a second was too short while the host compiled a shader:
 * CoreAnimation's catch-all takes it 10 s when its shader cache is empty (a
 * new driver), and a web page that read its canvas meanwhile got an empty
 * picture.  Another process's
 * work is rarely on the memory in question, so it holds nobody up for long.
 */
#define	PVGPU_CPU_WAIT_OWN	(30 * hz)
#define	PVGPU_CPU_WAIT_OTHERS	(hz / 2)

/*
 * The GPU work submitted until now is done (or the host went, or the time
 * above passed, or a signal came): for a CPU about to touch memory the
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
	const pid_t pid = curproc->p_pid;
	const int start = ticks;
	uint64_t until;
	int error = 0, waited;
	bool busy, own;

	mtx_lock(&pvgpu_host_mtx);
	until = pvgpu_host_seq;
	while (pvgpu_host_attached && error == 0) {
		busy = own = false;
		TAILQ_FOREACH(s, &pvgpu_inflight, link)
			if (s->kind == PVGPU_MSG_SUBMIT && s->seq <= until) {
				busy = true;
				own |= s->pid == pid;
			}
		TAILQ_FOREACH(s, &pvgpu_pending, link)
			if (s->kind == PVGPU_MSG_SUBMIT && s->seq <= until) {
				busy = true;
				own |= s->pid == pid;
			}
		waited = ticks - start;
		if (!busy || waited >= (own ? PVGPU_CPU_WAIT_OWN :
		    PVGPU_CPU_WAIT_OTHERS))
			break;
		error = msleep(&pvgpu_inflight, &pvgpu_host_mtx, PCATCH,
		    "pvgpuc", MAX(1, hz / 100));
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

/* Method 6, an event of a submission the host has (see "The host side"). */
static int
pvgpu_host_event(struct iokit_call *c)
{
	struct pvgpu_submission *s, *o;
	struct pvgpu_event *e = NULL, *oe;
	bool reached;

	if (c->scalar_in_cnt < 2)
		return (0xe00002c2);
	mtx_lock(&pvgpu_host_mtx);
	TAILQ_FOREACH(s, &pvgpu_inflight, link)
		if (s->kind == PVGPU_MSG_SUBMIT && s->seq == c->scalar_in[0])
			break;
	if (s != NULL)
		TAILQ_FOREACH(e, &s->events, link)
			if (e->off == c->scalar_in[1])
				break;
	if (e == NULL) {
		mtx_unlock(&pvgpu_host_mtx);
		return (0xe00002f0);		/* kIOReturnNotFound */
	}
	if (!e->wait) {
		/* ours now: the submission may go as soon as we unlock */
		TAILQ_REMOVE(&s->events, e, link);
		mtx_unlock(&pvgpu_host_mtx);
		darwin_iosev_gpu_signal(e->ev, e->value);
		darwin_iosev_drop(e->ev);
		free(e, M_TEMP);
		reached = true;
	} else {
		reached = darwin_iosev_value(e->ev) >= e->value;
		/* or by work before it: the host runs all in order */
		TAILQ_FOREACH(o, &pvgpu_inflight, link) {
			if (reached)
				break;
			if (o->kind != PVGPU_MSG_SUBMIT || o->seq > s->seq)
				continue;
			TAILQ_FOREACH(oe, &o->events, link)
				if (!oe->wait && oe->ev == e->ev &&
				    oe->value >= e->value &&
				    (o != s || oe->off < e->off))
					reached = true;
		}
		mtx_unlock(&pvgpu_host_mtx);
	}
	if (c->scalar_out_cnt >= 1) {
		c->scalar_out[0] = reached;
		c->scalar_out_cnt = 1;
	}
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
 * keyboard (darwin_hidevent.c): scalars kind, its three values and (if
 * there is a fifth) the display whose window it is from.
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
		pvgpu_pointer(c->scalar_in_cnt >= 5 ? (u_int)a[4] : 0,
		    (int32_t)a[1], (int32_t)a[2], (uint32_t)a[3]);
		return (0);
	case PVGPU_INPUT_SCROLL:
		darwin_hidevent_scroll((int32_t)a[1], (int32_t)a[2]);
		return (0);
	case PVGPU_INPUT_KEY:
		darwin_hidevent_key((uint32_t)a[1], (uint32_t)a[2], a[3] != 0);
		return (0);
	case PVGPU_INPUT_FOCUS:
	case PVGPU_INPUT_CLOSE:
	case PVGPU_INPUT_SIZE:
		pvgpu_window_event(c->scalar_in_cnt >= 5 ? (u_int)a[4] : 0,
		    a[0], (uint32_t)a[1], (uint32_t)a[2]);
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
	case PVGPU_HOST_EVENT:
		return (pvgpu_host_event(c));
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
	struct pvgpu_display *d;
	int n;
	u_int i;

	n = 1;
	TUNABLE_INT_FETCH("compat.darwin.pvgpu_displays", &n);
	pvgpu_ndisplays = n < 1 ? 1 : n > PVGPU_DISPLAYS_MAX ?
	    PVGPU_DISPLAYS_MAX : n;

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
	    iokit_value_number(pvgpu_ndisplays, 32));
	iokit_entry_set_userclient(gpu, darwin_pvgpu_accel.cls,
	    &darwin_pvgpu_accel_ops, NULL);
	iokit_entry_attach(gpu, dev, IOKIT_PLANE_SERVICE);

	for (i = 0; i < pvgpu_ndisplays; i++) {
		d = &pvgpu_displays[i];
		fb = iokit_entry_create(ENTRY_CLASSES("AppleParavirtFramebuffer\0"
		    "IOMobileFramebuffer"), "AppleParavirtFramebuffer");
		iokit_entry_set_property(fb, "external",
		    iokit_value_bool(i != 0));
		/* 0: named "primary", which QuartzCore's display 0 has to be */
		if (i == 0)
			iokit_entry_set_property(fb, "primary",
			    iokit_value_number(0, 32));
		/*
		 * IOMobileFramebufferRelbufInfo enables notification type 7 (a
		 * swap's buffers released, see IOMFB_NOTIFY_SWAP_DONE) only
		 * when this is set; without it QuartzCore logged "relbuf info
		 * notification enable failed" and WindowServer never learned
		 * its buffers were free.
		 */
		iokit_entry_set_property(fb, "SupportRelbufInfoCb",
		    iokit_value_number(1, 32));
		d->fb = fb;
		/* (all plugged in from the start: pvgpu_display_set) */
		d->on = true;
		d->width = i == 0 ? PVGPU_WIDTH : PVGPU_UNPLUGGED_WIDTH;
		d->height = i == 0 ? PVGPU_HEIGHT : PVGPU_UNPLUGGED_HEIGHT;
		darwin_pvgpu_modes(fb, d->width, d->height);
		if (i != 0)
			darwin_pvgpu_attrs(fb, i, d->width, d->height);
		d->surface = darwin_iosurface_create_kernel(d->width,
		    d->height, 4, PVGPU_FORMAT);
		iokit_entry_set_userclient(fb, darwin_pvgpu_fb.cls,
		    &darwin_pvgpu_fb_ops, d);
		iokit_entry_attach(fb, gpu, IOKIT_PLANE_SERVICE);
	}

	sx_init(&pvgpu_sx, "darwin pvgpu guests");
	mtx_init(&pvgpu_host_mtx, "darwin pvgpu host", NULL, MTX_DEF);
	mtx_init(&pvgpu_cursor_mtx, "darwin pvgpu cursor", NULL, MTX_DEF);
	pvgpu_cursor_want = pvgpu_cursor_at = 0;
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
	u_int i;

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
	mtx_destroy(&pvgpu_cursor_mtx);

	for (i = 0; i < PVGPU_DISPLAYS_MAX; i++)
		if (pvgpu_displays[i].surface != NULL)
			darwin_iosurface_release(pvgpu_displays[i].surface);
	memset(pvgpu_displays, 0, sizeof(pvgpu_displays));
}
