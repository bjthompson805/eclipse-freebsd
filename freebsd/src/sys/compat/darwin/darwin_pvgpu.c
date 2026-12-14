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

#include <sys/mach/iokit.h>

#include <compat/darwin/darwin.h>

#define	ENTRY_CLASSES(c)	c "\0IOService\0IORegistryEntry\0"

static struct darwin_iokit_stub darwin_pvgpu_accel = {
	.cls = "AppleParavirtDeviceUserClient",
};
static struct darwin_iokit_stub darwin_pvgpu_fb = {
	.cls = "IOMobileFramebufferUserClient",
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
	darwin_iokit_stub_userclient(fb, &darwin_pvgpu_fb);
	iokit_entry_attach(fb, gpu, IOKIT_PLANE_SERVICE);
}
