/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * This Mac's I/O Registry, for mach.ko's IOKit (compat/mach/iokit.c): the
 * entries Apple's daemons look up before anything else, with the values
 * darwin.ko reports elsewhere (darwin_sysctl.c, darwin/identity/README.md).
 * Built when darwin.ko loads, dropped when it unloads.
 *
 *	Root
 *	  J815AP		IOPlatformExpertDevice (IOService plane;
 *	    IOPMrootDomain	   "device-tree" in IODeviceTree)
 *	  IOResources		IOResources
 *	  IOPowerConnection	(IOPower plane)
 *	    IOPMrootDomain	(IOPower plane)
 *
 * The platform expert has the device tree root's model, compatible,
 * target-type and manufacturer (as data, as the ADT gives them), and
 * IOPlatformUUID, which is gethostuuid's (darwin_file.c: kern.hostuuid),
 * upper case as macOS writes it.  There is no IOPlatformSerialNumber (it
 * would have to be made up).  IOPMrootDomain has IOUserClientClass
 * RootDomainUserClient, so IORegisterForSystemPower's IOServiceOpen of it
 * works.  Its methods aren't implemented yet.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/jail.h>
#include <sys/kernel.h>
#include <sys/proc.h>
#include <sys/ucred.h>

#include <sys/mach/iokit.h>

#include <compat/darwin/darwin.h>

#define	ENTRY_CLASSES(c)	c "\0IOService\0IORegistryEntry\0"

static void
prop_cdata(struct iokit_object *e, const char *key, const char *s, size_t len)
{

	iokit_entry_set_property(e, key, iokit_value_data(s, len));
}

/* NUL-terminated string data, as the device tree's string properties */
#define	PROP_CDATA(e, key, lit)	prop_cdata(e, key, lit, sizeof(lit))

void
darwin_iokit_init(void)
{
	struct iokit_object *root, *pe, *res, *conn, *pm;
	char uuid[HOSTUUIDLEN];
	int i;

	root = iokit_registry_root();

	pe = iokit_entry_create(ENTRY_CLASSES("IOPlatformExpertDevice"),
	    "J815AP");
	iokit_entry_set_plane_name(pe, IOKIT_PLANE_DEVICETREE, "device-tree");
	PROP_CDATA(pe, "model", "Mac17,4");
	PROP_CDATA(pe, "compatible", "J815AP\0Mac17,4\0AppleARM");
	PROP_CDATA(pe, "target-type", "J815");
	PROP_CDATA(pe, "manufacturer", "Apple Inc.");
	PROP_CDATA(pe, "name", "device-tree");
	getcredhostuuid(curthread->td_ucred, uuid, sizeof(uuid));
	for (i = 0; uuid[i] != '\0'; i++)
		if (uuid[i] >= 'a' && uuid[i] <= 'f')
			uuid[i] -= 'a' - 'A';
	iokit_entry_set_property(pe, "IOPlatformUUID",
	    iokit_value_string(uuid));
	iokit_entry_attach(pe, root, IOKIT_PLANE_SERVICE);
	iokit_entry_attach(pe, root, IOKIT_PLANE_DEVICETREE);

	res = iokit_entry_create(ENTRY_CLASSES("IOResources"), "IOResources");
	iokit_entry_set_property(res, "IOKit", iokit_value_string("IOService"));
	iokit_entry_set_property(res, "IOBSD", iokit_value_string("IOService"));
	iokit_entry_attach(res, root, IOKIT_PLANE_SERVICE);

	conn = iokit_entry_create(ENTRY_CLASSES("IOPowerConnection"),
	    "IOPowerConnection");
	iokit_entry_attach(conn, root, IOKIT_PLANE_POWER);

	pm = iokit_entry_create(ENTRY_CLASSES("IOPMrootDomain"),
	    "IOPMrootDomain");
	iokit_entry_set_property(pm, "IOUserClientClass",
	    iokit_value_string("RootDomainUserClient"));
	iokit_entry_attach(pm, pe, IOKIT_PLANE_SERVICE);
	iokit_entry_attach(pm, conn, IOKIT_PLANE_POWER);
}

void
darwin_iokit_fini(void)
{

	iokit_registry_reset();
}
