/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * IODeviceTree:/chosen, /chosen/manifest-properties and /defaults, from
 * this boot's Apple device tree (ADT), the one iBoot built.
 *
 * libimage4's _darwin_el0_init (in cryptexd, among others) looks up
 * /chosen, /product, /defaults and /chosen/manifest-properties and panics
 * at the first that is missing; it then reads the chip's boot state (chip
 * and board ids, security domain and mode, production status, the boot
 * manifest's hash) from their properties.  Those are this boot's values,
 * set by iBoot, so they can't come from the static device tree on Preboot
 * the way /product's do (darwin_iokit.c).
 *
 * m1n1 copies the three nodes into the FDT, property for property, as
 * /apple-adt/chosen, /apple-adt/chosen/manifest-properties and
 * /apple-adt/defaults (boot/m1n1 src/kboot.c, dt_copy_adt), leaving out
 * placeholders, "name" and /chosen's random-seed.  They are read here
 * through OF_*, never from the ADT's own memory: mapping and reading that
 * range from darwin.ko froze the Mac.  With no /apple-adt (an older m1n1)
 * there are no such entries, as before.
 *
 * /chosen's chip-id (0x8142) is hidden from WindowServer: with it, its
 * framebuffer became a 10-bit extended-range surface ('&BGA', 0x26424741)
 * that darwin-display-host can't show, instead of BGRA, and the desktop stayed on
 * darwin-display-host's start-up logo.  Others need it: it is MobileGestalt's
 * ChipID, part of what akd tells Apple about the Mac at an iCloud sign-in.
 *
 * /apple-adt's own properties are some of the ADT root's (mlb-serial-number,
 * the main board's serial number, and the model and region numbers), which
 * macOS has on the platform expert.  An older m1n1 gives none.
 *
 * The Mac's hardware UUID (IOPlatformUUID) is made from /chosen's
 * unique-chip-id and chip-id, as xnu makes it
 * (IOPlatformExpertDevice::generatePlatformUUID), so it is the one the
 * Mac's own macOS has.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/malloc.h>

#include <sys/mach/iokit.h>

#include <crypto/sha1.h>

#include <dev/ofw/openfirm.h>

#include <compat/darwin/darwin.h>

static MALLOC_DEFINE(M_DARWIN_ADT, "darwin_adt", "Darwin ADT copies");

/* node's properties as e's, as data; path is for the log. */
static void
adt_props(phandle_t node, const char *path, struct iokit_object *e)
{
	char prop[64], prev[64];
	ssize_t len;
	void *buf;
	int n;

	n = 0;
	prev[0] = '\0';
	while (OF_nextprop(node, prev[0] == '\0' ? NULL : prev, prop,
	    sizeof(prop)) == 1) {
		prop[sizeof(prop) - 1] = '\0';
		strlcpy(prev, prop, sizeof(prev));
		if ((len = OF_getproplen(node, prop)) < 0 || len > 64 * 1024)
			continue;
		buf = malloc(MAX(len, 1), M_DARWIN_ADT, M_WAITOK);
		if (OF_getprop(node, prop, buf, len) == len) {
			iokit_entry_set_property(e, prop,
			    iokit_value_data(buf, len));
			n++;
		}
		free(buf, M_DARWIN_ADT);
	}
	darwin_log("darwin: ADT %s: %d properties\n", path, n);
}

/*
 * An IODeviceTree entry named name, under parent, with node's properties
 * as data (as xnu's IODeviceTree entries have them) and its name.
 * WindowServer doesn't see the property hide (NULL: it sees all).
 */
static struct iokit_object *
adt_entry(phandle_t node, const char *path, const char *name,
    const char *hide, struct iokit_object *parent)
{
	struct iokit_object *e;

	e = iokit_entry_create("IOService\0IORegistryEntry\0", name);
	iokit_entry_set_property(e, "name",
	    iokit_value_data(name, strlen(name) + 1));
	if (hide != NULL)
		iokit_entry_hide_property(e, hide, "WindowServer");
	adt_props(node, path, e);
	iokit_entry_attach(e, parent, IOKIT_PLANE_DEVICETREE);
	return (e);
}

/* The Mac's hardware UUID, in byte order; false without the chip's IDs. */
bool
darwin_platform_uuid(uint8_t uuid[16])
{
	static const uint8_t space[16] = { 0xA6, 0xDD, 0x4C, 0xCB, 0xB5, 0xE8,
	    0x4A, 0xF5, 0xAC, 0xDD, 0xB6, 0xDC, 0x6A, 0x05, 0x42, 0xB8 };
	uint8_t digest[SHA1_RESULTLEN], ecid[8], chip[4];
	SHA1_CTX ctx;
	phandle_t node;

	if ((node = OF_finddevice("/apple-adt/chosen")) == -1 ||
	    OF_getproplen(node, "unique-chip-id") != sizeof(ecid) ||
	    OF_getproplen(node, "chip-id") != sizeof(chip) ||
	    OF_getprop(node, "unique-chip-id", ecid, sizeof(ecid)) !=
	    sizeof(ecid) ||
	    OF_getprop(node, "chip-id", chip, sizeof(chip)) != sizeof(chip))
		return (false);
	SHA1Init(&ctx);
	SHA1Update(&ctx, space, sizeof(space));
	SHA1Update(&ctx, ecid, sizeof(ecid));
	SHA1Update(&ctx, chip, sizeof(chip));
	SHA1Final(digest, &ctx);
	digest[6] = (digest[6] & 0x0F) | 0x50;
	digest[8] = (digest[8] & 0x3F) | 0x80;
	memcpy(uuid, digest, 16);
	return (true);
}

/* Under pe (the platform expert, IODeviceTree's "device-tree"). */
void
darwin_adt_init(struct iokit_object *pe)
{
	struct iokit_object *chosen;
	phandle_t node;

	if ((node = OF_finddevice("/apple-adt")) != -1)
		adt_props(node, "/", pe);
	if ((node = OF_finddevice("/apple-adt/chosen")) != -1) {
		chosen = adt_entry(node, "/chosen", "chosen", "chip-id", pe);
		if ((node = OF_finddevice(
		    "/apple-adt/chosen/manifest-properties")) != -1)
			adt_entry(node, "/chosen/manifest-properties",
			    "manifest-properties", NULL, chosen);
	} else
		darwin_log("darwin: no /apple-adt in the FDT (m1n1)\n");
	if ((node = OF_finddevice("/apple-adt/defaults")) != -1)
		adt_entry(node, "/defaults", "defaults", NULL, pe);
}
