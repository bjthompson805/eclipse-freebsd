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
 * needs first: the display size (8) and the layer's default surface
 * (83, GetLayerDefaultSurface: a send right to an IOSurface darwin.ko
 * owns, 1920x1080 BGRA, which IOMFB then looks up with
 * IOSurfaceLookupFromMachPort).  Every other method is the stub's.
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
#define	IOMFB_M_LAYER_SURFACE	83	/* layer -> a port to its surface */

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
	darwin_iokit_stub_userclient(gpu, &darwin_pvgpu_accel);
	iokit_entry_attach(gpu, dev, IOKIT_PLANE_SERVICE);

	fb = iokit_entry_create(ENTRY_CLASSES("AppleParavirtFramebuffer\0"
	    "IOMobileFramebuffer"), "AppleParavirtFramebuffer");
	iokit_entry_set_property(fb, "external", iokit_value_bool(false));
	/* 0: named "primary", which QuartzCore's display 0 has to be */
	iokit_entry_set_property(fb, "primary", iokit_value_number(0, 32));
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
