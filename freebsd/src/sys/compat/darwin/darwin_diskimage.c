/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * DiskImages2's kernel driver (AppleDiskImages2.kext), for the Apple root:
 * AppleDiskImagesController, which makes a disk for an attached image, and
 * the AppleDiskImageDevice it makes.
 *
 * Who needs it first: Setup Assistant.  mbsystemadministration gives the
 * setup user a home on a RAM disk (-[MBSAServer _makeRAMDiskForUser:]):
 * StorageKit's SKDiskImage "ram://512m" attachNoMount, erase to APFS named
 * "setup", unmount, mount at /var/setup, chown.  The attach is DiskImages2's:
 * the diskimagescontroller XPC service finds AppleDiskImagesController
 * ("Failed to find DiskImages2 controller, driver might not be installed"
 * without it), opens it (IOServiceOpen type 0, DIDeviceCreatorUserClient)
 * and calls
 *
 *   struct method 0, create a device: 0x840 bytes in {u64 header (the ABI
 *   version, 0xb; byte 7 flags, 3 seen), u64 blocks, u32 block size, u8
 *   flags[4] (the last the interconnect location), u64 at 0x18 (0x180 seen:
 *   a mode, 0600?), u64 at 0x20, the instance's UUID at 0x28, the image's
 *   URL as a string at 0x40 ("ram://512m"), the rest not decoded}; out,
 *   12 bytes of room, {u64 the device's registry entry ID, u8 a flag};
 *   struct method 1: 0x1062 bytes in, not decoded.
 *
 * It then starts diskimagesiod, which opens the device (DIDeviceIOUser-
 * Client; methods 0 to 8 seen in it, none decoded) and serves the disk's
 * reads and writes on a Mac.
 *
 * THIS IS THE FIRST STAGE: the controller and the device are in the
 * registry, method 0 makes a device and answers with its ID, and every
 * call is logged (once a selector and process image) so that the rest can
 * be read from a run.  The device has no disk behind it yet.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/endian.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/queue.h>
#include <sys/sx.h>

#include <machine/atomic.h>

#include <sys/mach/iokit.h>

#include <compat/darwin/darwin.h>

#define	ENTRY_CLASSES(c)	c "\0IOService\0IORegistryEntry\0"

#define	kIOReturnSuccess	0
#define	kIOReturnBadArgument	((int)0xe00002c2)
#define	kIOReturnUnsupported	((int)0xe00002c7)

#define	DI_CREATE		0	/* the controller's methods */
#define	DI_CREATE_SIZE		0x840
#define	DI_CREATE_BLOCKS	0x08
#define	DI_CREATE_BLOCK_SIZE	0x10
#define	DI_CREATE_FLAGS		0x14
#define	DI_CREATE_IDS		0x18
#define	DI_CREATE_PERMISSIONS	0x20
#define	DI_CREATE_UUID		0x28
#define	DI_CREATE_URL		0x40	/* "ram://512m" */
#define	DI_CREATE_OUT		12	/* entry ID, flag */

#define	DI_DEV_PORTS		2	/* the device's methods */

static MALLOC_DEFINE(M_DARWIN_DI, "darwin_diskimage", "Darwin disk images");

struct di_device {
	LIST_ENTRY(di_device) link;
	struct iokit_object *entry;
	uint64_t	id;		/* its registry entry ID */
	uint64_t	blocks;
	uint32_t	block_size;
	uint8_t		uuid[16];
};

static struct sx di_sx;
static LIST_HEAD(, di_device) di_devices;
static struct iokit_object *di_controller;

/* What a call carries, for the log: the selector's first use says most. */
static void
di_log_call(const char *what, const struct iokit_call *c)
{
	const uint8_t *p = c->struct_in;
	static u_int said[2];
	uint32_t i, n;

	/* each selector of the controller's and of the device's, once */
	i = what[15] == 's';		/* "AppleDiskImages..." */
	if (c->selector < 32) {
		if ((said[i] & (1u << c->selector)) != 0)
			return;
		atomic_set_int(&said[i], 1u << c->selector);
	}
	darwin_log("darwin: %s: pid %d (%s) method %u: %u scalars in, %u "
	    "bytes in (%ju out of line), room for %u scalars, %u bytes (%ju "
	    "out of line)%s\n", what, curproc->p_pid, curproc->p_comm,
	    c->selector, c->scalar_in_cnt, c->struct_in_size,
	    (uintmax_t)c->ool_in_size, c->scalar_out_cnt, c->struct_out_size,
	    (uintmax_t)c->ool_out_size, c->wake != NULL ? ", async" : "");
	for (i = 0; i < c->scalar_in_cnt && i < 8; i++)
		darwin_log("darwin: %s: method %u scalar %u: 0x%jx\n", what,
		    c->selector, i, (uintmax_t)c->scalar_in[i]);
	n = MIN(c->struct_in_size, 96);
	for (i = 0; p != NULL && i < n; i += 16)
		darwin_log("darwin: %s: method %u in +0x%02x: %*D\n", what,
		    c->selector, i, (int)MIN(16, n - i), p + i, " ");
}

/* ---- the device (AppleDiskImageDevice, DIDeviceIOUserClient) ---- */

static int
di_dev_open(void *arg, uint32_t type, struct proc *p, void **privp)
{
	struct di_device *d = arg;

	darwin_log("darwin: AppleDiskImageDevice 0x%jx: pid %d (%s) opened "
	    "it, type %u\n", (uintmax_t)d->id, p->p_pid, p->p_comm, type);
	*privp = d;
	return (kIOReturnSuccess);
}

static void
di_dev_close(void *priv)
{
	struct di_device *d = priv;

	darwin_log("darwin: AppleDiskImageDevice 0x%jx: closed\n",
	    (uintmax_t)d->id);
}

static int
di_dev_method(void *priv __unused, struct iokit_call *c)
{
	uint32_t i;

	di_log_call("AppleDiskImageDevice", c);
	c->ool_out_size = 0;
	switch (c->selector) {
	case DI_DEV_PORTS:
		/*
		 * DIIOManager::driverConnect, "IOAllocatePortsArrayCall-
		 * Method": how many I/O ports the daemon would have (one a
		 * thread; 20 asked on this Mac), and back how many it gets
		 * (the low 16 bits are read).  As many as it asks.
		 */
		if (c->scalar_in_cnt < 1 || c->scalar_out_cnt < 1)
			return (kIOReturnBadArgument);
		c->scalar_out[0] = c->scalar_in[0] & 0xffff;
		c->scalar_out_cnt = 1;
		c->struct_out_size = 0;
		return (kIOReturnSuccess);
	}
	/*
	 * NOT DECODED YET: taken, and answered with zeros of the size the
	 * caller left room for, so that a run shows the calls that follow.
	 */
	for (i = 0; i < c->scalar_out_cnt; i++)
		c->scalar_out[i] = 0;
	if (c->struct_out != NULL)
		memset(c->struct_out, 0, c->struct_out_size);
	return (kIOReturnSuccess);
}

static void
di_dev_notify_port(void *priv, uint32_t type, void *port, uint64_t reference)
{
	struct di_device *d = priv;

	darwin_log("darwin: AppleDiskImageDevice 0x%jx: notification port "
	    "type %u reference 0x%jx%s\n", (uintmax_t)d->id, type,
	    (uintmax_t)reference, port == NULL ? " (taken away)" : "");
	iokit_port_release(port);
}

static const struct iokit_uc_ops di_dev_ops = {
	.open = di_dev_open,
	.close = di_dev_close,
	.method = di_dev_method,
	.notify_port = di_dev_notify_port,
};

/* ---- the controller (DIDeviceCreatorUserClient) ---- */

static int
di_create(struct iokit_call *c)
{
	const uint8_t *in = c->struct_in;
	struct di_device *d;
	uint8_t out[DI_CREATE_OUT];
	uint64_t ids;

	if (in == NULL || c->struct_in_size < DI_CREATE_SIZE ||
	    c->struct_out == NULL || c->struct_out_size < DI_CREATE_OUT)
		return (kIOReturnBadArgument);
	d = malloc(sizeof(*d), M_DARWIN_DI, M_WAITOK | M_ZERO);
	memcpy(&d->blocks, in + DI_CREATE_BLOCKS, sizeof(d->blocks));
	memcpy(&d->block_size, in + DI_CREATE_BLOCK_SIZE,
	    sizeof(d->block_size));
	memcpy(d->uuid, in + DI_CREATE_UUID, sizeof(d->uuid));
	memcpy(&ids, in + DI_CREATE_IDS, sizeof(ids));

	d->entry = iokit_entry_create(ENTRY_CLASSES("AppleDiskImageDevice"),
	    "AppleDiskImageDevice");
	d->id = iokit_entry_id(d->entry);
	iokit_entry_set_property(d->entry, "IOClass",
	    iokit_value_string("AppleDiskImageDevice"));
	iokit_entry_set_property(d->entry, "CFBundleIdentifier",
	    iokit_value_string("com.apple.driver.DiskImages2"));
	iokit_entry_set_userclient(d->entry, "DIDeviceIOUserClient",
	    &di_dev_ops, d);
	iokit_entry_attach(d->entry, di_controller, IOKIT_PLANE_SERVICE);
	sx_xlock(&di_sx);
	LIST_INSERT_HEAD(&di_devices, d, link);
	sx_xunlock(&di_sx);

	darwin_log("darwin: AppleDiskImagesController: device 0x%jx: %ju "
	    "blocks of %u bytes, flags %4D, 0x%jx, 0x%jx, instance %16D, "
	    "\"%.64s\"\n", (uintmax_t)d->id, (uintmax_t)d->blocks,
	    d->block_size, in + DI_CREATE_FLAGS, " ", (uintmax_t)ids,
	    (uintmax_t)le64dec(in + DI_CREATE_PERMISSIONS), d->uuid, "",
	    (const char *)in + DI_CREATE_URL);

	/*
	 * The flag: 1, a device made by this call.  With 0 the service goes
	 * on "Attaching to an existing device" (one it found by its instance
	 * on a Mac), and diskimagesiod refuses: "this daemon instance has no
	 * such device yet", error 155.
	 */
	memset(out, 0, sizeof(out));
	memcpy(out, &d->id, sizeof(d->id));
	out[8] = 1;
	memcpy(c->struct_out, out, sizeof(out));
	c->struct_out_size = sizeof(out);
	return (kIOReturnSuccess);
}

static int
di_ctl_open(void *arg __unused, uint32_t type, struct proc *p, void **privp)
{

	darwin_log("darwin: AppleDiskImagesController: pid %d (%s) opened "
	    "it, type %u\n", p->p_pid, p->p_comm, type);
	*privp = NULL;
	return (kIOReturnSuccess);
}

static int
di_ctl_method(void *priv __unused, struct iokit_call *c)
{
	int kr;

	di_log_call("AppleDiskImagesController", c);
	c->scalar_out_cnt = 0;
	c->ool_out_size = 0;
	if (c->selector == DI_CREATE) {
		kr = di_create(c);
		if (kr != kIOReturnSuccess)
			c->struct_out_size = 0;
		return (kr);
	}
	c->struct_out_size = 0;
	return (kIOReturnUnsupported);		/* the next stage */
}

static const struct iokit_uc_ops di_ctl_ops = {
	.open = di_ctl_open,
	.method = di_ctl_method,
};

void
darwin_diskimage_init(struct iokit_object *res)
{

	sx_init(&di_sx, "darwin disk images");
	LIST_INIT(&di_devices);
	di_controller = iokit_entry_create(
	    ENTRY_CLASSES("AppleDiskImagesController"),
	    "AppleDiskImagesController");
	iokit_entry_set_property(di_controller, "IOClass",
	    iokit_value_string("AppleDiskImagesController"));
	iokit_entry_set_property(di_controller, "IOProviderClass",
	    iokit_value_string("IOResources"));
	iokit_entry_set_property(di_controller, "IOMatchCategory",
	    iokit_value_string("AppleDiskImagesController"));
	iokit_entry_set_property(di_controller, "CFBundleIdentifier",
	    iokit_value_string("com.apple.driver.DiskImages2"));
	iokit_entry_set_userclient(di_controller, "DIDeviceCreatorUserClient",
	    &di_ctl_ops, NULL);
	iokit_entry_attach(di_controller, res, IOKIT_PLANE_SERVICE);
}

/* After iokit_registry_reset has closed the connections and the entries. */
void
darwin_diskimage_fini(void)
{
	struct di_device *d;

	while ((d = LIST_FIRST(&di_devices)) != NULL) {
		LIST_REMOVE(d, link);
		free(d, M_DARWIN_DI);
	}
	di_controller = NULL;
	sx_destroy(&di_sx);
}
