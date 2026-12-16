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
 * THE DISK.  On a Mac the device is an IOBlockStorageDevice whose reads
 * and writes the kernel hands to diskimagesiod, which has the image.  Here
 * the kernel keeps the blocks itself, in a swap-backed object: the one
 * image asked for is a RAM disk, which has no file, and so the daemon is
 * left idle on the ports it was given (MY CHOICE; an image from a file
 * would need the daemon's protocol, or the file opened here).  Under the
 * device are the entries IOKit's storage family makes, IOBlockStorageDriver
 * and the IOMedia for the whole disk, and in /dev its nodes, diskN and
 * rdiskN (both character devices: FreeBSD has no block ones), which take
 * Darwin's disk ioctls (sys/disk.h) as they are, the numbers encoded as
 * FreeBSD's.  N starts at 4: a Mac's own disks have the lower ones.  An
 * APFS container written to the disk gets apfs.kext's objects and a disk
 * of its own (darwin_apfs.c; di_disk_close).
 *
 * Every call is logged (once a selector and process image) so that the
 * rest can be read from a run.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/capsicum.h>
#include <sys/conf.h>
#include <sys/endian.h>
#include <sys/file.h>
#include <sys/ioccom.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/queue.h>
#include <sys/rwlock.h>
#include <sys/sx.h>
#include <sys/uio.h>
#include <sys/vnode.h>

#include <machine/atomic.h>

#include <vm/vm.h>
#include <vm/vm_object.h>
#include <vm/vm_page.h>
#include <vm/vm_pager.h>

#include <sys/mach/iokit.h>

#include <compat/darwin/darwin.h>

#define	ENTRY_CLASSES(c)	c "\0IOService\0IORegistryEntry\0"
#define	STORAGE_CLASSES(c)	c "\0IOStorage\0IOService\0IORegistryEntry\0"

/* Darwin's sys/disk.h */
#define	D_DKIOCEJECT			_IO('d', 21)
#define	D_DKIOCSYNCHRONIZECACHE		_IO('d', 22)
#define	D_DKIOCISFORMATTED		_IOR('d', 23, uint32_t)
#define	D_DKIOCGETBLOCKSIZE		_IOR('d', 24, uint32_t)
#define	D_DKIOCGETBLOCKCOUNT		_IOR('d', 25, uint64_t)
#define	D_DKIOCGETBSDUNIT		_IOR('d', 27, uint32_t)
#define	D_DKIOCISWRITABLE		_IOR('d', 29, uint32_t)
#define	D_DKIOCREQUESTIDLE		_IO('d', 30)
#define	D_DKIOCGETMAXBLOCKCOUNTREAD	_IOR('d', 64, uint64_t)
#define	D_DKIOCGETMAXBLOCKCOUNTWRITE	_IOR('d', 65, uint64_t)
#define	D_DKIOCGETMAXSEGMENTCOUNTREAD	_IOR('d', 66, uint64_t)
#define	D_DKIOCGETMAXSEGMENTCOUNTWRITE	_IOR('d', 67, uint64_t)
#define	D_DKIOCGETMAXSEGMENTBYTECOUNTREAD _IOR('d', 68, uint64_t)
#define	D_DKIOCGETMAXSEGMENTBYTECOUNTWRITE _IOR('d', 69, uint64_t)
#define	D_DKIOCGETMAXBYTECOUNTREAD	_IOR('d', 70, uint64_t)
#define	D_DKIOCGETMAXBYTECOUNTWRITE	_IOR('d', 71, uint64_t)
#define	D_DKIOCISVIRTUAL		_IOR('d', 72, uint32_t)
#define	D_DKIOCGETBASE			_IOR('d', 73, uint64_t)
#define	D_DKIOCGETMINSEGMENTALIGNMENTBYTECOUNT _IOR('d', 74, uint64_t)
#define	D_DKIOCGETMAXSEGMENTADDRESSABLEBITCOUNT _IOR('d', 75, uint64_t)
#define	D_DKIOCGETFEATURES		_IOR('d', 76, uint32_t)
#define	D_DKIOCGETPHYSICALBLOCKSIZE	_IOR('d', 77, uint32_t)
#define	D_DKIOCGETCOMMANDPOOLSIZE	_IOR('d', 78, uint32_t)
#define	D_DKIOCISSOLIDSTATE		_IOR('d', 79, uint32_t)

#define	DI_FIRST_UNIT		4
#define	DI_MAX_BYTES		(4ULL << 30)	/* an image's size, at most */
#define	DI_IO_MAX		(1ULL << 20)	/* a transfer's, as told */

#define	kIOReturnSuccess	0
#define	kIOReturnNoMemory	((int)0xe00002bd)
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

#define	DI_ALIASES		16	/* nodes beyond a disk's own two */

static MALLOC_DEFINE(M_DARWIN_DI, "darwin_diskimage", "Darwin disk images");

struct di_device {
	LIST_ENTRY(di_device) link;
	struct iokit_object *entry;
	uint64_t	id;		/* its registry entry ID */
	uint64_t	blocks;
	uint32_t	block_size;
	uint8_t		uuid[16];
	u_int		unit;		/* disk<unit> */
	uint64_t	size;		/* bytes */
	vm_object_t	obj;		/* the blocks */
	struct cdev	*dev, *rdev;	/* disk<unit>, rdisk<unit> */
	struct iokit_object *media;	/* the whole disk's IOMedia */
	bool		tasted;		/* an APFS container was found on it */
	/* more nodes for these blocks: an APFS container's, its volumes' */
	struct cdev	*alias[DI_ALIASES];
	u_int		naliases;
};

static struct sx di_sx;
static LIST_HEAD(, di_device) di_devices;
static struct iokit_object *di_controller;
static u_int di_next_unit;

/* ---- the disk's nodes ---- */

static int
di_disk_rw(struct cdev *dev, struct uio *uio, int ioflag __unused)
{
	struct di_device *d = dev->si_drv1;

	if (uio->uio_offset < 0)
		return (EINVAL);
	if ((uint64_t)uio->uio_offset >= d->size)
		return (uio->uio_rw == UIO_WRITE && uio->uio_resid != 0 ?
		    ENOSPC : 0);
	/* to the end of the disk, and a short count there */
	return (uiomove_object(d->obj, d->size, uio));
}

static int
di_disk_ioctl(struct cdev *dev, u_long cmd, caddr_t data, int fflag __unused,
    struct thread *td)
{
	struct di_device *d = dev->si_drv1;
	static u_int said[8];
	u_int n = cmd & 0xff;

	switch (cmd) {
	case D_DKIOCGETBLOCKSIZE:
	case D_DKIOCGETPHYSICALBLOCKSIZE:
		*(uint32_t *)data = d->block_size;
		return (0);
	case D_DKIOCGETBLOCKCOUNT:
		*(uint64_t *)data = d->blocks;
		return (0);
	case D_DKIOCGETBSDUNIT:
		*(uint32_t *)data = dev2unit(dev);
		return (0);
	case D_DKIOCISFORMATTED:
	case D_DKIOCISWRITABLE:
	case D_DKIOCISVIRTUAL:
	case D_DKIOCISSOLIDSTATE:
		*(uint32_t *)data = 1;
		return (0);
	case D_DKIOCGETFEATURES:		/* no unmap, no barrier */
		*(uint32_t *)data = 0;
		return (0);
	case D_DKIOCGETCOMMANDPOOLSIZE:
		*(uint32_t *)data = 32;
		return (0);
	case D_DKIOCGETBASE:
		*(uint64_t *)data = 0;
		return (0);
	case D_DKIOCGETMAXBLOCKCOUNTREAD:
	case D_DKIOCGETMAXBLOCKCOUNTWRITE:
		*(uint64_t *)data = DI_IO_MAX / d->block_size;
		return (0);
	case D_DKIOCGETMAXBYTECOUNTREAD:
	case D_DKIOCGETMAXBYTECOUNTWRITE:
	case D_DKIOCGETMAXSEGMENTBYTECOUNTREAD:
	case D_DKIOCGETMAXSEGMENTBYTECOUNTWRITE:
		*(uint64_t *)data = DI_IO_MAX;
		return (0);
	case D_DKIOCGETMAXSEGMENTCOUNTREAD:
	case D_DKIOCGETMAXSEGMENTCOUNTWRITE:
		*(uint64_t *)data = DI_IO_MAX / PAGE_SIZE;
		return (0);
	case D_DKIOCGETMINSEGMENTALIGNMENTBYTECOUNT:
		*(uint64_t *)data = 4;
		return (0);
	case D_DKIOCGETMAXSEGMENTADDRESSABLEBITCOUNT:
		*(uint64_t *)data = 64;
		return (0);
	case D_DKIOCSYNCHRONIZECACHE:
	case D_DKIOCREQUESTIDLE:
	case D_DKIOCEJECT:
		return (0);
	}
	/* DKIOCSYNCHRONIZE (22 with a range) and DKIOCUNMAP (31): nothing
	   to do for memory; the blocks an unmap names are kept */
	if (IOCGROUP(cmd) == 'd' && (n == 22 || n == 31))
		return (0);
	if (n / 32 < nitems(said) && (said[n / 32] & (1u << (n % 32))) == 0) {
		atomic_set_int(&said[n / 32], 1u << (n % 32));
		darwin_log("darwin: disk%u: pid %d (%s): ioctl %#lx ('%c', "
		    "%u, len %lu) not known\n", d->unit, td->td_proc->p_pid,
		    td->td_proc->p_comm, cmd, (int)IOCGROUP(cmd) & 0x7f, n,
		    (u_long)IOCPARM_LEN(cmd));
	}
	return (ENOTTY);
}

/*
 * What apfs.kext does when a disk's content changes: on the last close
 * (newfs_apfs's, in an erase), an APFS container in block 0 gets its
 * registry objects and its own disk, which is these blocks again
 * (darwin_apfs.c, through darwin_diskimage_alias).  Once: a container
 * that goes away is not followed (no erase after one yet).
 */
static int
di_disk_close(struct cdev *dev, int fflag __unused, int devtype __unused,
    struct thread *td __unused)
{
	struct di_device *d = dev->si_drv1;
	uint8_t b[512];
	struct iovec iov;
	struct uio uio;
	u_int unit;

	sx_xlock(&di_sx);
	if (d->media == NULL || d->tasted)
		goto out;
	iov.iov_base = b;
	iov.iov_len = sizeof(b);
	uio.uio_iov = &iov;
	uio.uio_iovcnt = 1;
	uio.uio_offset = 0;
	uio.uio_resid = sizeof(b);
	uio.uio_segflg = UIO_SYSSPACE;
	uio.uio_rw = UIO_READ;
	uio.uio_td = curthread;
	if (uiomove_object(d->obj, d->size, &uio) != 0 || uio.uio_resid != 0 ||
	    !darwin_apfs_is_container(b))
		goto out;
	d->tasted = true;
	unit = di_next_unit++;
	sx_xunlock(&di_sx);
	darwin_apfs_container(d, d->media, b, d->size, unit);
	return (0);
out:
	sx_xunlock(&di_sx);
	return (0);
}

static struct cdevsw di_cdevsw = {
	.d_version =	D_VERSION,
	.d_flags =	D_DISK,
	.d_close =	di_disk_close,
	.d_read =	di_disk_rw,
	.d_write =	di_disk_rw,
	.d_ioctl =	di_disk_ioctl,
	.d_name =	"darwin_disk",
};

/*
 * Whether name (as in /dev: "disk5s1") is a node of a disk here, and its
 * disk's size: a mount of it is darwin_mount.c's.
 */
bool
darwin_diskimage_node(const char *name, uint64_t *sizep)
{
	struct di_device *d;
	u_int i;
	bool found = false;

	sx_slock(&di_sx);
	LIST_FOREACH(d, &di_devices, link) {
		if (d->dev != NULL && strcmp(devtoname(d->dev), name) == 0)
			found = true;
		for (i = 0; !found && i < d->naliases; i++)
			found = strcmp(devtoname(d->alias[i]), name) == 0;
		if (found) {
			*sizep = d->size;
			break;
		}
	}
	sx_sunlock(&di_sx);
	return (found);
}

/* Whether fd is one of the disks here: its ioctls are Darwin's (darwin_ioctl). */
bool
darwin_is_diskimage_fd(struct thread *td, int fd)
{
	struct file *fp;
	struct vnode *vp;
	bool disk = false;

	if (fget(td, fd, &cap_ioctl_rights, &fp) != 0)
		return (false);
	vp = fp->f_vnode;
	if (fp->f_type == DTYPE_VNODE && vp != NULL && vp->v_type == VCHR &&
	    vp->v_rdev != NULL)
		disk = vp->v_rdev->si_devsw == &di_cdevsw;
	fdrop(fp, td);
	return (disk);
}

/* name and r<name>, for d's blocks; unit is what DKIOCGETBSDUNIT says */
static int
di_disk_nodes(struct di_device *d, const char *name, u_int unit,
    struct cdev **devp, struct cdev **rdevp)
{
	struct make_dev_args mda;
	int error;

	make_dev_args_init(&mda);
	mda.mda_devsw = &di_cdevsw;
	mda.mda_uid = UID_ROOT;
	mda.mda_gid = GID_OPERATOR;
	mda.mda_mode = 0640;
	mda.mda_unit = unit;
	mda.mda_si_drv1 = d;
	error = make_dev_s(&mda, devp, "%s", name);
	if (error == 0)
		error = make_dev_s(&mda, rdevp, "r%s", name);
	return (error);
}

static int
di_disk_make(struct di_device *d)
{
	char name[16];

	d->obj = vm_pager_allocate(OBJT_SWAP, NULL, d->size, VM_PROT_DEFAULT,
	    0, NULL);
	if (d->obj == NULL)
		return (ENOMEM);
	snprintf(name, sizeof(name), "disk%u", d->unit);
	return (di_disk_nodes(d, name, d->unit, &d->dev, &d->rdev));
}

/*
 * More nodes for a disk's blocks (disk is the di_device darwin_apfs_
 * container was given): an APFS container's disk, a volume's.  On a Mac
 * those read through apfs.kext; here they are the same blocks.
 */
int
darwin_diskimage_alias(void *disk, const char *name, u_int unit)
{
	struct di_device *d = disk;
	int error;

	sx_xlock(&di_sx);
	if (d->naliases + 2 > DI_ALIASES)
		error = ENOSPC;
	else if ((error = di_disk_nodes(d, name, unit,
	    &d->alias[d->naliases], &d->alias[d->naliases + 1])) == 0)
		d->naliases += 2;
	sx_xunlock(&di_sx);
	if (error != 0)
		darwin_log("darwin: disk%u: no node %s: %d\n", d->unit, name,
		    error);
	return (error);
}

static void
di_disk_free(struct di_device *d)
{

	if (d->dev != NULL)
		destroy_dev(d->dev);
	if (d->rdev != NULL)
		destroy_dev(d->rdev);
	for (u_int i = 0; i < nitems(d->alias); i++)
		if (d->alias[i] != NULL)
			destroy_dev(d->alias[i]);
	if (d->obj != NULL)
		vm_object_deallocate(d->obj);
	free(d, M_DARWIN_DI);
}

/*
 * What IOKit's storage family puts under an IOBlockStorageDevice: its
 * driver and the whole disk's IOMedia, with the properties DiskImages2
 * and DiskArbitration read.
 */
static void
di_disk_publish(struct di_device *d)
{
	struct iokit_object *drv, *media;
	char name[16];

	drv = iokit_entry_create(STORAGE_CLASSES("IOBlockStorageDriver"),
	    "IOBlockStorageDriver");
	iokit_entry_set_property(drv, "IOClass",
	    iokit_value_string("IOBlockStorageDriver"));
	iokit_entry_set_property(drv, "IOProviderClass",
	    iokit_value_string("IOBlockStorageDevice"));
	iokit_entry_set_property(drv, "CFBundleIdentifier",
	    iokit_value_string("com.apple.iokit.IOStorageFamily"));
	iokit_entry_attach(drv, d->entry, IOKIT_PLANE_SERVICE);

	media = iokit_entry_create(STORAGE_CLASSES("IOMedia"),
	    "Apple Disk Image Media");
	snprintf(name, sizeof(name), "disk%u", d->unit);
	iokit_entry_set_property(media, "IOClass",
	    iokit_value_string("IOMedia"));
	iokit_entry_set_property(media, "CFBundleIdentifier",
	    iokit_value_string("com.apple.iokit.IOStorageFamily"));
	iokit_entry_set_property(media, "BSD Name", iokit_value_string(name));
	iokit_entry_set_property(media, "BSD Unit",
	    iokit_value_number(d->unit, 32));
	iokit_entry_set_property(media, "BSD Major",
	    iokit_value_number(1, 32));
	iokit_entry_set_property(media, "BSD Minor",
	    iokit_value_number(d->unit, 32));
	iokit_entry_set_property(media, "Size",
	    iokit_value_number(d->size, 64));
	iokit_entry_set_property(media, "Preferred Block Size",
	    iokit_value_number(d->block_size, 64));
	iokit_entry_set_property(media, "Whole", iokit_value_bool(true));
	iokit_entry_set_property(media, "Leaf", iokit_value_bool(true));
	iokit_entry_set_property(media, "Writable", iokit_value_bool(true));
	iokit_entry_set_property(media, "Removable", iokit_value_bool(true));
	iokit_entry_set_property(media, "Ejectable", iokit_value_bool(true));
	iokit_entry_set_property(media, "Open", iokit_value_bool(false));
	iokit_entry_set_property(media, "Content", iokit_value_string(""));
	iokit_entry_set_property(media, "Content Hint",
	    iokit_value_string(""));
	iokit_entry_attach(media, drv, IOKIT_PLANE_SERVICE);

	iokit_entry_publish(d->entry);
	iokit_entry_publish(drv);
	iokit_entry_publish(media);
	sx_xlock(&di_sx);
	d->media = media;		/* for an APFS container (di_disk_close) */
	sx_xunlock(&di_sx);
}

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
	struct iokit_value *v;
	uint8_t out[DI_CREATE_OUT];
	char url[128], uuid[40];
	uint64_t ids;
	const uint8_t *u;

	if (in == NULL || c->struct_in_size < DI_CREATE_SIZE ||
	    c->struct_out == NULL || c->struct_out_size < DI_CREATE_OUT)
		return (kIOReturnBadArgument);
	d = malloc(sizeof(*d), M_DARWIN_DI, M_WAITOK | M_ZERO);
	memcpy(&d->blocks, in + DI_CREATE_BLOCKS, sizeof(d->blocks));
	memcpy(&d->block_size, in + DI_CREATE_BLOCK_SIZE,
	    sizeof(d->block_size));
	memcpy(d->uuid, in + DI_CREATE_UUID, sizeof(d->uuid));
	memcpy(&ids, in + DI_CREATE_IDS, sizeof(ids));
	if (d->block_size < 512 || d->block_size > PAGE_SIZE ||
	    !powerof2(d->block_size) || d->blocks == 0 ||
	    d->blocks > DI_MAX_BYTES / d->block_size) {
		free(d, M_DARWIN_DI);
		return (kIOReturnBadArgument);
	}
	d->size = d->blocks * d->block_size;
	sx_xlock(&di_sx);
	d->unit = di_next_unit++;
	sx_xunlock(&di_sx);
	if (di_disk_make(d) != 0) {
		di_disk_free(d);
		return (kIOReturnNoMemory);
	}
	strlcpy(url, (const char *)in + DI_CREATE_URL, sizeof(url));
	u = d->uuid;
	snprintf(uuid, sizeof(uuid), "%02X%02X%02X%02X-%02X%02X-%02X%02X-"
	    "%02X%02X-%02X%02X%02X%02X%02X%02X", u[0], u[1], u[2], u[3], u[4],
	    u[5], u[6], u[7], u[8], u[9], u[10], u[11], u[12], u[13], u[14],
	    u[15]);

	d->entry = iokit_entry_create("AppleDiskImageDevice\0"
	    "IOBlockStorageDevice\0IOService\0IORegistryEntry\0",
	    "AppleDiskImageDevice");
	d->id = iokit_entry_id(d->entry);
	iokit_entry_set_property(d->entry, "IOClass",
	    iokit_value_string("AppleDiskImageDevice"));
	iokit_entry_set_property(d->entry, "CFBundleIdentifier",
	    iokit_value_string("com.apple.driver.DiskImages2"));
	iokit_entry_set_property(d->entry, "InstanceID",
	    iokit_value_string(uuid));
	iokit_entry_set_property(d->entry, "DiskImageURL",
	    iokit_value_string(url));
	/* a Mac's values for a disk image; a RAM one's were not looked at */
	v = iokit_value_dict();
	iokit_value_dict_set(v, "Physical Interconnect",
	    iokit_value_string("Virtual Interface"));
	iokit_value_dict_set(v, "Physical Interconnect Location",
	    iokit_value_string("File"));
	iokit_entry_set_property(d->entry, "Protocol Characteristics", v);
	v = iokit_value_dict();
	iokit_value_dict_set(v, "Vendor Name", iokit_value_string("Apple"));
	iokit_value_dict_set(v, "Product Name",
	    iokit_value_string("Disk Image"));
	iokit_value_dict_set(v, "Product Revision Level",
	    iokit_value_string("1"));
	iokit_entry_set_property(d->entry, "Device Characteristics", v);
	/*
	 * DiskArbitration's DADiskCreateFromIOMedia searches the IOMedia and
	 * its parents for an icon and makes no disk without one.
	 */
	v = iokit_value_dict();
	iokit_value_dict_set(v, "CFBundleIdentifier",
	    iokit_value_string("com.apple.iokit.IOStorageFamily"));
	iokit_value_dict_set(v, "IOBundleResourceFile",
	    iokit_value_string("Removable.icns"));
	iokit_entry_set_property(d->entry, "IOMediaIcon", v);
	iokit_entry_set_userclient(d->entry, "DIDeviceIOUserClient",
	    &di_dev_ops, d);
	iokit_entry_attach(d->entry, di_controller, IOKIT_PLANE_SERVICE);
	sx_xlock(&di_sx);
	LIST_INSERT_HEAD(&di_devices, d, link);
	sx_xunlock(&di_sx);
	di_disk_publish(d);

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
	di_next_unit = DI_FIRST_UNIT;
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
		di_disk_free(d);
	}
	di_controller = NULL;
	sx_destroy(&di_sx);
}
