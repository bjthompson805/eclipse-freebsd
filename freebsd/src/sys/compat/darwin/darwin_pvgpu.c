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
 * AppleParavirtGPUMetalIOGPUFamily.bundle.  For now both the GPU and the
 * framebuffer have darwin_iokit.c's stub user clients: every call succeeds
 * with nothing in it and is logged once, to learn what they need.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/proc.h>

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

struct darwin_pvgpu_accel_conn {
	uint32_t	type;
};

static int
darwin_pvgpu_accel_open(void *arg __unused, uint32_t type,
    struct proc *p __unused, void **privp)
{
	struct darwin_pvgpu_accel_conn *ac;

	ac = malloc(sizeof(*ac), M_TEMP, M_WAITOK | M_ZERO);
	ac->type = type;
	*privp = ac;
	return (0);
}

static void
darwin_pvgpu_accel_close(void *priv)
{

	free(priv, M_TEMP);
}

static int
darwin_pvgpu_accel_method(void *priv, struct iokit_call *c)
{
	struct darwin_pvgpu_accel_conn *ac = priv;
	uint8_t *out;

	switch (c->selector) {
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
