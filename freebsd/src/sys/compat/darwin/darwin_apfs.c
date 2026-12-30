/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * apfs.kext's objects, for the Apple root: what it puts in the registry
 * when a disk holds an APFS container, and the system's container (the
 * Apple root's own file systems, below).  NO FILE SYSTEM: nothing here
 * reads or writes APFS beyond the container superblock's UUID.
 *
 * Who needs it first: Setup Assistant's RAM disk (darwin_diskimage.c).
 * StorageKit erases it to APFS through DiskManagement, which formats it
 * HFS, runs newfs_apfs on the whole disk (an empty container: no volume
 * yet) and then waits for the container's own disk, the one apfs.kext
 * publishes, before it adds the volume ("setup").  On a Mac:
 *
 *   IOMedia diskN (Whole)                 the physical store
 *     AppleAPFSContainerScheme            matches Whole, or Content Hint
 *                                         7C3457EF-... (a GPT partition)
 *       AppleAPFSMedia diskM (Whole)      the container's disk, Content
 *                                         EF57347C-0000-11AA-AA11-...
 *         AppleAPFSContainer              user client AppleAPFSUserClient
 *           AppleAPFSVolume diskMsK       a volume (Content 41504653-...)
 *
 * The container's node, diskM, reads and writes the same blocks as diskN
 * (the caller's: darwin_diskimage.c makes it).
 *
 * The user client (APFS.framework's calls): method 0, a volume (APFSVolume-
 * Create: published, nothing written); 8, the space info, an object out
 * (io_connect_method_var_output); 9, a volume's role by fs index (APFS-
 * VolumeRoleFind); 13, a volume keybag entry (APFSVolumeGetUnlockRecord):
 * not found, no volume here has a keybag.  Every other call is taken,
 * answered with zeros and logged.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/endian.h>
#include <sys/jail.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/md5.h>
#include <sys/mount.h>
#include <sys/mutex.h>
#include <sys/vnode.h>
#include <sys/proc.h>
#include <sys/queue.h>

#include <machine/atomic.h>

#include <sys/mach/iokit.h>

#include <compat/darwin/darwin.h>

#define	STORAGE_CLASSES(c)	c "\0IOStorage\0IOService\0IORegistryEntry\0"

#define	kIOReturnSuccess	0
#define	kIOReturnNoMemory	((int)0xe00002bd)
#define	kIOReturnBadArgument	((int)0xe00002c2)
#define	kIOReturnNoSpace	((int)0xe00002c4)
#define	kIOReturnNotFound	((int)0xe00002f0)

#define	APFS_CONTAINER_CONTENT	"EF57347C-0000-11AA-AA11-00306543ECAC"

#define	NX_MAGIC_OFF		0x20	/* the container superblock's */
#define	NX_BLOCK_SIZE_OFF	0x24
#define	NX_UUID_OFF		0x48
#define	NX_MAX_FS_OFF		0xb4	/* nx_max_file_systems */

/* the container user client's methods */
#define	APFS_VOLUME_CREATE	0	/* APFSVolumeCreate: struct in, out */
#define	APFS_SPACE_INFO		8	/* an object: the container's space */
#define	APFS_VOLUME_ROLE	9	/* APFSVolumeRoleFind: in {u32 fs
					   index, u32 0}, out {u16 role, ...} */
#define	APFS_KEYBAG_ENTRY	13	/* APFSVolumeGetUnlockRecord: in {u32
					   fs index, UUID, u16 tag}, out 520
					   bytes, the entry */

#define	APFS_ROLES		16	/* volumes whose role is kept */

/* method 0's input (APFS.framework fills it from the properties) */
#define	VC_SIZE			504
#define	VC_ROLE			54	/* u16, APFS_VOL_ROLE_* */
#define	VC_NAME			56	/* 256 bytes, UTF-8 */
#define	VC_NAME_LEN		256

#define	APFS_VOLUME_CONTENT	"41504653-0000-11AA-AA11-00306543ECAC"

/* blocks an empty container's metadata takes, about (newfs_apfs's) */
#define	APFS_META_BLOCKS	64

static MALLOC_DEFINE(M_DARWIN_APFS, "darwin_apfs", "Darwin APFS containers");

struct apfs_container {
	LIST_ENTRY(apfs_container) link;
	void		*disk;		/* darwin_diskimage.c's, for nodes */
	struct iokit_object *cont;	/* AppleAPFSContainer */
	char		name[16];	/* its disk's BSD name */
	u_int		unit;
	uint64_t	size;		/* bytes */
	uint32_t	block_size;
	uint32_t	max_volumes;
	uint32_t	volumes;	/* made (method 0), none removed */
	uint16_t	role[APFS_ROLES];	/* each volume's (fs index) */
	char		uuid[40];
};

/* every container made, and their volume counts */
static struct mtx apfs_mtx;
MTX_SYSINIT(darwin_apfs, &apfs_mtx, "darwin apfs", MTX_DEF);
static LIST_HEAD(, apfs_container) apfs_containers =
    LIST_HEAD_INITIALIZER(apfs_containers);
static darwin_seen_t apfs_seen;		/* the selectors logged */

/* Whether block 0 (at least 0x58 bytes of it) is a container superblock. */
bool
darwin_apfs_is_container(const uint8_t *b)
{

	return (memcmp(b + NX_MAGIC_OFF, "NXSB", 4) == 0);
}

static int
apfs_open(void *arg, uint32_t type, struct proc *p, void **privp)
{
	struct apfs_container *ct = arg;

	darwin_log("darwin: apfs: pid %d (%s) opened %s, type %u\n",
	    p->p_pid, p->p_comm, ct->name, type);
	*privp = ct;
	return (kIOReturnSuccess);
}

static void
apfs_close(void *priv __unused)
{
}

/*
 * APFS.framework's APFSExtendedSpaceInfo (and APFSContainerGetMaxVolumeCount
 * through it): {BSD name: {...}}, apfs.kext's keys; DiskManagement reads
 * size, used and reserve.  An empty container's figures, roughly.
 */
static struct iokit_value *
apfs_space_info(const struct apfs_container *ct)
{
	struct iokit_value *d, *top;
	uint64_t used;

	used = (uint64_t)APFS_META_BLOCKS * ct->block_size;
	d = iokit_value_dict();
	iokit_value_dict_set(d, "size", iokit_value_number(ct->size, 64));
	iokit_value_dict_set(d, "blksize",
	    iokit_value_number(ct->block_size, 64));
	iokit_value_dict_set(d, "used", iokit_value_number(used, 64));
	iokit_value_dict_set(d, "free",
	    iokit_value_number(ct->size - used, 64));
	iokit_value_dict_set(d, "reserve", iokit_value_number(0, 64));
	iokit_value_dict_set(d, "Volume count",
	    iokit_value_number(atomic_load_int(&ct->volumes), 32));
	iokit_value_dict_set(d, "Max volume count",
	    iokit_value_number(ct->max_volumes, 32));
	top = iokit_value_dict();
	iokit_value_dict_set(top, ct->name, d);
	return (top);
}

static void apfs_set_media(struct iokit_object *m, u_int unit,
    const char *name, uint64_t size, uint32_t block_size, const char *uuid);

static void
apfs_uuid_string(uint8_t u[16], int version, char *uuid, size_t len)
{
	u[6] = (u[6] & 0x0f) | version << 4;
	u[8] = (u[8] & 0x3f) | 0x80;
	snprintf(uuid, len, "%02X%02X%02X%02X-%02X%02X-%02X%02X-"
	    "%02X%02X-%02X%02X%02X%02X%02X%02X", u[0], u[1], u[2], u[3], u[4],
	    u[5], u[6], u[7], u[8], u[9], u[10], u[11], u[12], u[13], u[14],
	    u[15]);
}

static void
apfs_uuid_random(char *uuid, size_t len)
{
	uint8_t u[16];

	arc4rand(u, sizeof(u), 0);
	apfs_uuid_string(u, 4, uuid, len);
}

/*
 * The UUID of the system's disk, container or volume called what: made of
 * the host's UUID and that name (as a version 3 UUID is), so that it is the
 * same after each start, as a Mac's is.  Bookmarks hold it: with a new one
 * at each load, the Dock took its Downloads for another folder every time.
 * Without a host UUID, a random one.
 */
static void
apfs_uuid_system(const char *what, char *uuid, size_t len)
{
	static const char prefix[] = "eclipse-apfs:";
	char host[HOSTUUIDLEN];
	uint8_t u[MD5_DIGEST_LENGTH];
	MD5_CTX ctx;

	getcredhostuuid(thread0.td_ucred, host, sizeof(host));
	if (host[0] == '\0' || strcmp(host, DEFAULT_HOSTUUID) == 0) {
		apfs_uuid_random(uuid, len);
		return;
	}
	MD5Init(&ctx);
	MD5Update(&ctx, prefix, sizeof(prefix) - 1);
	MD5Update(&ctx, host, strlen(host));
	MD5Update(&ctx, ":", 1);
	MD5Update(&ctx, what, strlen(what));
	MD5Final(u, &ctx);
	apfs_uuid_string(u, 3, uuid, len);
}

/*
 * A volume as apfs.kext publishes it: AppleAPFSVolume diskMsK (K = index
 * + 1) under the container, role (APFS_VOL_ROLE_*) and its name in Role.
 * Its UUID is uuid, or a new one when that is NULL; group, if not NULL,
 * the volume group's (VolGroupUUID).
 */
static void
apfs_volume_publish(struct apfs_container *ct, uint32_t index,
    const char *vname, uint16_t role, const char *rolename, const char *uuid,
    const char *group)
{
	struct iokit_object *v;
	struct iokit_value *roles;
	char bsd[24], newuuid[40];

	if (index < APFS_ROLES)
		ct->role[index] = role;
	snprintf(bsd, sizeof(bsd), "%ss%u", ct->name, index + 1);
	if (uuid == NULL) {
		apfs_uuid_random(newuuid, sizeof(newuuid));
		uuid = newuuid;
	}
	v = iokit_entry_create(STORAGE_CLASSES("AppleAPFSVolume\0IOMedia"),
	    bsd);
	apfs_set_media(v, ct->unit, bsd, ct->size, ct->block_size, uuid);
	iokit_entry_set_property(v, "IOClass",
	    iokit_value_string("AppleAPFSVolume"));
	iokit_entry_set_property(v, "Whole", iokit_value_bool(false));
	iokit_entry_set_property(v, "Leaf", iokit_value_bool(true));
	iokit_entry_set_property(v, "Content",
	    iokit_value_string(APFS_VOLUME_CONTENT));
	iokit_entry_set_property(v, "Content Hint",
	    iokit_value_string(APFS_VOLUME_CONTENT));
	iokit_entry_set_property(v, "Partition ID",
	    iokit_value_number(index + 1, 32));
	iokit_entry_set_property(v, "RoleValue", iokit_value_number(role, 32));
	roles = iokit_value_array();
	if (rolename != NULL)
		iokit_value_array_add(roles, iokit_value_string(rolename));
	iokit_entry_set_property(v, "Role", roles);
	iokit_entry_set_property(v, "Status", iokit_value_string("Online"));
	iokit_entry_set_property(v, "FullName", iokit_value_string(vname));
	if (group != NULL)
		iokit_entry_set_property(v, "VolGroupUUID",
		    iokit_value_string(group));
	/* its location, K: APFSVolumeRoleFind takes the fs index from it */
	snprintf(bsd, sizeof(bsd), "%u", index + 1);
	iokit_entry_set_location(v, bsd);
	iokit_entry_attach(v, ct->cont, IOKIT_PLANE_SERVICE);
	iokit_entry_publish(v);
}

/*
 * APFSVolumeCreate: a volume, as apfs.kext publishes it, with its nodes.
 * Nothing is written to the container: the volume is only the registry's
 * and the nodes'.  Out: its fs index (u32).
 */
static int
apfs_volume_create(struct apfs_container *ct, struct iokit_call *c)
{
	const uint8_t *in = c->struct_in;
	char vname[VC_NAME_LEN], bsd[24];
	uint32_t index;
	uint16_t role;

	if (in == NULL || c->struct_in_size < VC_SIZE ||
	    c->struct_out == NULL || c->struct_out_size < sizeof(index))
		return (kIOReturnBadArgument);
	if (ct->disk == NULL)
		return (kIOReturnNoSpace);	/* the system's: no more */
	strlcpy(vname, (const char *)in + VC_NAME, sizeof(vname));
	role = le16dec(in + VC_ROLE);
	mtx_lock(&apfs_mtx);
	if (ct->volumes >= ct->max_volumes) {
		mtx_unlock(&apfs_mtx);
		return (kIOReturnNoSpace);
	}
	index = ct->volumes++;
	mtx_unlock(&apfs_mtx);

	snprintf(bsd, sizeof(bsd), "%ss%u", ct->name, index + 1);
	darwin_log("darwin: apfs: pid %d (%s): volume \"%s\" (role 0x%x) in "
	    "%s: %s, fs index %u\n", curproc->p_pid, curproc->p_comm, vname,
	    role, ct->name, bsd, index);
	if (darwin_diskimage_alias(ct->disk, bsd, ct->unit) != 0)
		return (kIOReturnNoMemory);
	apfs_volume_publish(ct, index, vname, role, NULL, NULL, NULL);

	memcpy(c->struct_out, &index, sizeof(index));
	c->struct_out_size = sizeof(index);
	return (kIOReturnSuccess);
}

static int
apfs_method(void *priv, struct iokit_call *c)
{
	struct apfs_container *ct = priv;
	uint32_t i;

	darwin_iokit_log_call("apfs", apfs_seen, c);
	if (c->selector == APFS_VOLUME_CREATE) {
		c->scalar_out_cnt = 0;
		c->ool_out_size = 0;
		return (apfs_volume_create(ct, c));
	}
	if (c->selector == APFS_VOLUME_ROLE) {
		uint32_t index;
		uint16_t role;

		if (c->struct_in == NULL || c->struct_in_size < 4 ||
		    c->struct_out == NULL || c->struct_out_size < 2)
			return (kIOReturnBadArgument);
		index = le32dec(c->struct_in);
		if (index >= atomic_load_int(&ct->volumes) ||
		    index >= APFS_ROLES)
			return (kIOReturnNotFound);
		role = ct->role[index];
		memset(c->struct_out, 0, c->struct_out_size);
		memcpy(c->struct_out, &role, sizeof(role));
		c->scalar_out_cnt = 0;
		c->ool_out_size = 0;
		return (kIOReturnSuccess);
	}
	/*
	 * No volume is encrypted, so none has a keybag entry: a user's
	 * unlock record (tag 3) is not there.  A zeroed success read as
	 * one: opendirectoryd then would not set the setup user's password
	 * ("Cannot update user's existing SEP credential").
	 */
	if (c->selector == APFS_KEYBAG_ENTRY) {
		c->scalar_out_cnt = 0;
		c->struct_out_size = 0;
		c->ool_out_size = 0;
		return (kIOReturnNotFound);
	}
	if (c->selector == APFS_SPACE_INFO && c->var_out_ok) {
		c->scalar_out_cnt = 0;
		c->struct_out_size = 0;
		c->ool_out_size = 0;
		c->var_out = apfs_space_info(ct);
		return (kIOReturnSuccess);
	}
	for (i = 0; i < c->scalar_out_cnt; i++)
		c->scalar_out[i] = 0;
	if (c->struct_out != NULL)
		memset(c->struct_out, 0, c->struct_out_size);
	c->ool_out_size = 0;
	return (kIOReturnSuccess);
}

static void
apfs_notify_port(void *priv __unused, uint32_t type, void *port,
    uint64_t reference)
{

	darwin_log("darwin: apfs: pid %d (%s): notification port type %u "
	    "reference 0x%jx%s\n", curproc->p_pid, curproc->p_comm, type,
	    (uintmax_t)reference, port == NULL ? " (taken away)" : "");
	iokit_port_release(port);
}

static const struct iokit_uc_ops apfs_ops = {
	.open = apfs_open,
	.close = apfs_close,
	.method = apfs_method,
	.notify_port = apfs_notify_port,
};

static void
apfs_set_media(struct iokit_object *m, u_int unit, const char *name,
    uint64_t size, uint32_t block_size, const char *uuid)
{

	iokit_entry_set_property(m, "IOClass",
	    iokit_value_string("AppleAPFSMedia"));
	iokit_entry_set_property(m, "CFBundleIdentifier",
	    iokit_value_string("com.apple.filesystems.apfs"));
	iokit_entry_set_property(m, "BSD Name", iokit_value_string(name));
	iokit_entry_set_property(m, "BSD Unit", iokit_value_number(unit, 32));
	iokit_entry_set_property(m, "BSD Major", iokit_value_number(1, 32));
	iokit_entry_set_property(m, "BSD Minor", iokit_value_number(unit, 32));
	iokit_entry_set_property(m, "Size", iokit_value_number(size, 64));
	iokit_entry_set_property(m, "Preferred Block Size",
	    iokit_value_number(block_size, 64));
	iokit_entry_set_property(m, "Whole", iokit_value_bool(true));
	iokit_entry_set_property(m, "Leaf", iokit_value_bool(false));
	iokit_entry_set_property(m, "Writable", iokit_value_bool(true));
	iokit_entry_set_property(m, "Removable", iokit_value_bool(false));
	iokit_entry_set_property(m, "Ejectable", iokit_value_bool(false));
	iokit_entry_set_property(m, "Open", iokit_value_bool(true));
	iokit_entry_set_property(m, "Content",
	    iokit_value_string(APFS_CONTAINER_CONTENT));
	iokit_entry_set_property(m, "Content Hint",
	    iokit_value_string(APFS_CONTAINER_CONTENT));
	iokit_entry_set_property(m, "UUID", iokit_value_string(uuid));
}

/*
 * Under media (the physical store's IOMedia), the container that nxsb
 * (its block 0) describes, its disk numbered unit; disk is darwin_disk-
 * image.c's, whose blocks the container's nodes and its volumes' read.
 * Returns the container's IOMedia (AppleAPFSMedia), published.
 */
static struct iokit_object *apfs_container_publish(struct apfs_container *ct,
    struct iokit_object *media);

struct iokit_object *
darwin_apfs_container(void *disk, struct iokit_object *media,
    const uint8_t *nxsb, uint64_t size, u_int unit)
{
	struct apfs_container *ct;
	const uint8_t *u = nxsb + NX_UUID_OFF;

	/* kept until darwin.ko unloads, as the disk is (darwin_apfs_fini) */
	ct = malloc(sizeof(*ct), M_DARWIN_APFS, M_WAITOK | M_ZERO);
	ct->disk = disk;
	ct->unit = unit;
	snprintf(ct->name, sizeof(ct->name), "disk%u", unit);
	ct->size = size;
	ct->block_size = le32dec(nxsb + NX_BLOCK_SIZE_OFF);
	ct->max_volumes = MAX(le32dec(nxsb + NX_MAX_FS_OFF), 1);
	snprintf(ct->uuid, sizeof(ct->uuid), "%02X%02X%02X%02X-%02X%02X-"
	    "%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X", u[0], u[1], u[2],
	    u[3], u[4], u[5], u[6], u[7], u[8], u[9], u[10], u[11], u[12],
	    u[13], u[14], u[15]);
	darwin_log("darwin: apfs: container %s (block size %u): %s\n",
	    ct->uuid, ct->block_size, ct->name);
	(void)darwin_diskimage_alias(disk, ct->name, unit);
	return (apfs_container_publish(ct, media));
}

/*
 * ct's registry objects under media (the physical store's IOMedia): the
 * scheme, the container's IOMedia (returned) and the container.
 */
static struct iokit_object *
apfs_container_publish(struct apfs_container *ct, struct iokit_object *media)
{
	struct iokit_object *scheme, *cmedia, *cont;
	const char *uuid = ct->uuid;
	uint64_t size = ct->size;
	uint32_t bs = ct->block_size;
	u_int unit = ct->unit;

	scheme = iokit_entry_create(STORAGE_CLASSES(
	    "AppleAPFSContainerScheme\0IOPartitionScheme"),
	    "AppleAPFSContainerScheme");
	iokit_entry_set_property(scheme, "IOClass",
	    iokit_value_string("AppleAPFSContainerScheme"));
	iokit_entry_set_property(scheme, "IOProviderClass",
	    iokit_value_string("IOMedia"));
	iokit_entry_set_property(scheme, "IOMatchCategory",
	    iokit_value_string("IOStorage"));
	iokit_entry_set_property(scheme, "CFBundleIdentifier",
	    iokit_value_string("com.apple.filesystems.apfs"));
	iokit_entry_attach(scheme, media, IOKIT_PLANE_SERVICE);

	cmedia = iokit_entry_create(STORAGE_CLASSES("AppleAPFSMedia\0IOMedia"),
	    "AppleAPFSMedia");
	apfs_set_media(cmedia, unit, ct->name, size, bs, uuid);
	iokit_entry_attach(cmedia, scheme, IOKIT_PLANE_SERVICE);

	cont = iokit_entry_create(STORAGE_CLASSES(
	    "AppleAPFSContainer\0IOPartitionScheme"), "AppleAPFSContainer");
	iokit_entry_set_property(cont, "IOClass",
	    iokit_value_string("AppleAPFSContainer"));
	iokit_entry_set_property(cont, "IOProviderClass",
	    iokit_value_string("IOMedia"));
	iokit_entry_set_property(cont, "IOMatchCategory",
	    iokit_value_string("IOStorage"));
	iokit_entry_set_property(cont, "CFBundleIdentifier",
	    iokit_value_string("com.apple.filesystems.apfs"));
	iokit_entry_set_property(cont, "UUID", iokit_value_string(uuid));
	iokit_entry_set_property(cont, "ContainerBlockSize",
	    iokit_value_number(bs, 32));
	iokit_entry_set_userclient(cont, "AppleAPFSUserClient", &apfs_ops, ct);
	iokit_entry_attach(cont, cmedia, IOKIT_PLANE_SERVICE);
	ct->cont = cont;
	mtx_lock(&apfs_mtx);
	LIST_INSERT_HEAD(&apfs_containers, ct, link);
	mtx_unlock(&apfs_mtx);

	iokit_entry_publish(scheme);
	iokit_entry_publish(cmedia);
	iokit_entry_publish(cont);
	return (cmedia);
}

/*
 * ---- the system's APFS: the Apple root's own file systems ----
 *
 * An Apple silicon Mac's internal disk0 is a GPT disk whose first
 * partition, the iBoot System Container, holds APFS container disk1
 * (iSCPreboot, xART, Hardware, Recovery) and whose second holds the system's
 * container, disk3 (System /, Preboot, Recovery, VM, Data, Update); launchd's
 * boot tasks (apfs_boot_util, which / being APFS runs) mount their volumes
 * under /System/Volumes, finding them by role, disk1's by its partition's
 * type.  Apple's code asks of a path's file system what APFS it is, too:
 * libodaccesstoken (opendirectoryd, a password change) statfs's
 * /var/db/dslocal, looks the mount's device up in IOKit and wants an
 * AppleAPFSVolume; StorageKit wants the BSD name of /.
 *
 * Here each volume a Mac mounts is a ZFS dataset of the host's, mounted
 * where the Mac mounts it (darwin/apple/mkroot.sh makes them), and the
 * registry gets those containers, with no nodes behind them: statfs
 * (darwin_file.c) names a dataset's mount by its volume's device, type
 * apfs, and the Data volume's firmlinks (nullfs of its directories) Data;
 * a mount of a volume (darwin_mount.c) finds its dataset already there.
 * (The user's choices, 2026-12-16: give the Apple root an APFS identity;
 * one ZFS dataset per volume.)
 */
#define	SYS_DISK_UNIT		0	/* the physical store, disk0 */
#define	SYS_BLOCK_SIZE		4096
#define	ISC_SIZE		(512ULL << 20)	/* the iBoot System Container */

/* GPT partition types (Content) */
#define	GPT_APPLE_APFS		"7C3457EF-0000-11AA-AA11-00306543ECAC"
#define	GPT_APPLE_ISC		"69646961-6700-11AA-AA11-00306543ECAC"

static const struct {
	const char	*content;	/* the partition's type */
	const char	*name;		/* its BSD name */
	u_int		unit;		/* its container's disk */
} apfs_sys_parts[] = {
	{ GPT_APPLE_ISC,	"disk0s1", 1 },
	{ GPT_APPLE_APFS,	"disk0s2", 3 },
};
#define	SYS_ISC			0	/* apfs_sys_parts[]: the iSC */
#define	SYS_MAIN		1	/* the system's container */

static const struct {
	u_int		part;		/* apfs_sys_parts[] */
	const char	*name;
	uint16_t	role;		/* APFS_VOL_ROLE_* */
	const char	*rolename;
	const char	*path;		/* where a Mac mounts it, or NULL */
	const char	*dev;
} apfs_sys_volumes[] = {		/* in their containers' order */
	{ SYS_ISC,  "iSCPreboot",	  0x0010, "Preboot",
	    "/System/Volumes/iSCPreboot",	"/dev/disk1s1" },
	{ SYS_ISC,  "xART",		  0x0100, "xART",
	    "/System/Volumes/xarts",		"/dev/disk1s2" },
	{ SYS_ISC,  "Hardware",		  0x0140, "Hardware",
	    "/System/Volumes/Hardware",		"/dev/disk1s3" },
	{ SYS_ISC,  "Recovery",		  0x0004, "Recovery",
	    NULL,				"/dev/disk1s4" },
	{ SYS_MAIN, "Macintosh HD",	  0x0001, "System",
	    "/",				"/dev/disk3s1" },
	{ SYS_MAIN, "Preboot",		  0x0010, "Preboot",
	    "/System/Volumes/Preboot",		"/dev/disk3s2" },
	{ SYS_MAIN, "Recovery",		  0x0004, "Recovery",
	    NULL,				"/dev/disk3s3" },
	{ SYS_MAIN, "VM",		  0x0008, "VM",
	    "/System/Volumes/VM",		"/dev/disk3s4" },
	{ SYS_MAIN, "Macintosh HD - Data", 0x0040, "Data",
	    "/System/Volumes/Data",		"/dev/disk3s5" },
	{ SYS_MAIN, "Update",		  0x00c0, "Update",
	    "/System/Volumes/Update",		"/dev/disk3s6" },
};
#define	SYS_SYSTEM		4	/* apfs_sys_volumes[]: the System volume */
#define	SYS_DATA		8	/* apfs_sys_volumes[]: the Data volume */

/*
 * Each system volume's UUID, the same at each load (apfs_uuid_system): its
 * AppleAPFSVolume's UUID and getattrlist's VOL_UUID for its mount
 * (darwin_apfs_sys_uuid).  The System
 * and Data volumes are one volume group, as on a Mac (VolGroupUUID), and
 * the group's UUID is kern.bootuuid, which apfs_boot_util looks the boot
 * volume up by (darwin_apfs_boot_uuid).
 */
static char apfs_sys_uuid[10][40];
static char apfs_sys_group[40];

/* The internal disk the system container is on: device, driver, disk0. */
static struct iokit_object *
apfs_sys_disk(struct iokit_object *res, uint64_t size)
{
	struct iokit_object *dev, *drv, *media;
	struct iokit_value *v;

	dev = iokit_entry_create("AppleDarwinRootDevice\0IOBlockStorageDevice\0"
	    "IOService\0IORegistryEntry\0", "AppleDarwinRootDevice");
	iokit_entry_set_property(dev, "IOClass",
	    iokit_value_string("AppleDarwinRootDevice"));
	v = iokit_value_dict();
	iokit_value_dict_set(v, "Physical Interconnect",
	    iokit_value_string("Apple Fabric"));
	iokit_value_dict_set(v, "Physical Interconnect Location",
	    iokit_value_string("Internal"));
	iokit_entry_set_property(dev, "Protocol Characteristics", v);
	v = iokit_value_dict();
	iokit_value_dict_set(v, "CFBundleIdentifier",
	    iokit_value_string("com.apple.iokit.IOStorageFamily"));
	iokit_value_dict_set(v, "IOBundleResourceFile",
	    iokit_value_string("Internal.icns"));
	iokit_entry_set_property(dev, "IOMediaIcon", v);
	iokit_entry_attach(dev, res, IOKIT_PLANE_SERVICE);

	drv = iokit_entry_create(STORAGE_CLASSES("IOBlockStorageDriver"),
	    "IOBlockStorageDriver");
	iokit_entry_set_property(drv, "IOClass",
	    iokit_value_string("IOBlockStorageDriver"));
	iokit_entry_attach(drv, dev, IOKIT_PLANE_SERVICE);

	media = iokit_entry_create(STORAGE_CLASSES("IOMedia"), "disk0");
	iokit_entry_set_property(media, "IOClass",
	    iokit_value_string("IOMedia"));
	iokit_entry_set_property(media, "BSD Name",
	    iokit_value_string("disk0"));
	iokit_entry_set_property(media, "BSD Unit",
	    iokit_value_number(SYS_DISK_UNIT, 32));
	iokit_entry_set_property(media, "BSD Major", iokit_value_number(1, 32));
	iokit_entry_set_property(media, "BSD Minor",
	    iokit_value_number(SYS_DISK_UNIT, 32));
	iokit_entry_set_property(media, "Size", iokit_value_number(size, 64));
	iokit_entry_set_property(media, "Preferred Block Size",
	    iokit_value_number(SYS_BLOCK_SIZE, 64));
	iokit_entry_set_property(media, "Whole", iokit_value_bool(true));
	iokit_entry_set_property(media, "Leaf", iokit_value_bool(false));
	iokit_entry_set_property(media, "Writable", iokit_value_bool(true));
	iokit_entry_set_property(media, "Removable", iokit_value_bool(false));
	iokit_entry_set_property(media, "Ejectable", iokit_value_bool(false));
	iokit_entry_set_property(media, "Open", iokit_value_bool(true));
	iokit_entry_set_property(media, "Content",
	    iokit_value_string("GUID_partition_scheme"));
	iokit_entry_set_property(media, "Content Hint",
	    iokit_value_string(""));
	iokit_entry_attach(media, drv, IOKIT_PLANE_SERVICE);
	iokit_entry_publish(dev);
	iokit_entry_publish(drv);
	iokit_entry_publish(media);
	return (media);
}

/* disk0's GPT: its scheme, under media (disk0). */
static struct iokit_object *
apfs_sys_scheme(struct iokit_object *media)
{
	struct iokit_object *scheme;

	scheme = iokit_entry_create(STORAGE_CLASSES(
	    "IOGUIDPartitionScheme\0IOPartitionScheme"),
	    "IOGUIDPartitionScheme");
	iokit_entry_set_property(scheme, "IOClass",
	    iokit_value_string("IOGUIDPartitionScheme"));
	iokit_entry_set_property(scheme, "IOProviderClass",
	    iokit_value_string("IOMedia"));
	iokit_entry_set_property(scheme, "IOMatchCategory",
	    iokit_value_string("IOStorage"));
	iokit_entry_set_property(scheme, "Content Mask",
	    iokit_value_string("GUID_partition_scheme"));
	iokit_entry_attach(scheme, media, IOKIT_PLANE_SERVICE);
	iokit_entry_publish(scheme);
	return (scheme);
}

/* Partition i (apfs_sys_parts[]) of disk0, of size bytes, under scheme. */
static struct iokit_object *
apfs_sys_partition(struct iokit_object *scheme, u_int i, uint64_t size)
{
	struct iokit_object *part;
	char uuid[40], loc[8];

	apfs_uuid_system(apfs_sys_parts[i].name, uuid, sizeof(uuid));
	part = iokit_entry_create(STORAGE_CLASSES("IOMedia"),
	    apfs_sys_parts[i].name);
	iokit_entry_set_property(part, "IOClass",
	    iokit_value_string("IOMedia"));
	iokit_entry_set_property(part, "BSD Name",
	    iokit_value_string(apfs_sys_parts[i].name));
	iokit_entry_set_property(part, "BSD Unit",
	    iokit_value_number(SYS_DISK_UNIT, 32));
	iokit_entry_set_property(part, "BSD Major", iokit_value_number(1, 32));
	iokit_entry_set_property(part, "BSD Minor",
	    iokit_value_number(i + 1, 32));
	iokit_entry_set_property(part, "Size", iokit_value_number(size, 64));
	iokit_entry_set_property(part, "Preferred Block Size",
	    iokit_value_number(SYS_BLOCK_SIZE, 64));
	iokit_entry_set_property(part, "Whole", iokit_value_bool(false));
	iokit_entry_set_property(part, "Leaf", iokit_value_bool(false));
	iokit_entry_set_property(part, "Writable", iokit_value_bool(true));
	iokit_entry_set_property(part, "Removable", iokit_value_bool(false));
	iokit_entry_set_property(part, "Ejectable", iokit_value_bool(false));
	iokit_entry_set_property(part, "Open", iokit_value_bool(true));
	iokit_entry_set_property(part, "Content",
	    iokit_value_string(apfs_sys_parts[i].content));
	iokit_entry_set_property(part, "Content Hint",
	    iokit_value_string(apfs_sys_parts[i].content));
	iokit_entry_set_property(part, "Partition ID",
	    iokit_value_number(i + 1, 32));
	iokit_entry_set_property(part, "UUID", iokit_value_string(uuid));
	snprintf(loc, sizeof(loc), "%u", i + 1);
	iokit_entry_set_location(part, loc);
	iokit_entry_attach(part, scheme, IOKIT_PLANE_SERVICE);
	iokit_entry_publish(part);
	return (part);
}

/*
 * Under res (IOResources): the system disk, its partitions, their
 * containers and the containers' volumes.
 */
void
darwin_apfs_init(struct iokit_object *res)
{
	struct iokit_object *scheme;
	struct apfs_container *ct;
	struct statfs *sf;
	uint64_t size, csize;
	u_int i, v, n;

	/* the size the host's root file system has */
	sf = &rootvnode->v_mount->mnt_stat;
	size = MAX((uint64_t)sf->f_blocks * sf->f_bsize, 2ULL << 30);
	scheme = apfs_sys_scheme(apfs_sys_disk(res, size));
	CTASSERT(nitems(apfs_sys_uuid) == nitems(apfs_sys_volumes));
	for (v = 0; v < nitems(apfs_sys_volumes); v++)
		apfs_uuid_system(apfs_sys_volumes[v].dev, apfs_sys_uuid[v],
		    sizeof(apfs_sys_uuid[v]));
	apfs_uuid_system("group", apfs_sys_group, sizeof(apfs_sys_group));
	for (i = 0; i < nitems(apfs_sys_parts); i++) {
		csize = i == SYS_ISC ? ISC_SIZE : size - ISC_SIZE;
		ct = malloc(sizeof(*ct), M_DARWIN_APFS, M_WAITOK | M_ZERO);
		ct->disk = NULL;			/* no nodes */
		ct->unit = apfs_sys_parts[i].unit;
		snprintf(ct->name, sizeof(ct->name), "disk%u", ct->unit);
		ct->size = csize;
		ct->block_size = SYS_BLOCK_SIZE;
		ct->max_volumes = 100;
		apfs_uuid_system(ct->name, ct->uuid, sizeof(ct->uuid));
		for (v = 0; v < nitems(apfs_sys_volumes); v++)
			if (apfs_sys_volumes[v].part == i)
				ct->volumes++;
		apfs_container_publish(ct,
		    apfs_sys_partition(scheme, i, csize));
		for (v = 0, n = 0; v < nitems(apfs_sys_volumes); v++)
			if (apfs_sys_volumes[v].part == i)
				apfs_volume_publish(ct, n++,
				    apfs_sys_volumes[v].name,
				    apfs_sys_volumes[v].role,
				    apfs_sys_volumes[v].rolename,
				    apfs_sys_uuid[v],
				    v == SYS_SYSTEM || v == SYS_DATA ?
				    apfs_sys_group : NULL);
	}
}

/* kern.bootuuid: the System and Data volumes' group (see above). */
const char *
darwin_apfs_boot_uuid(void)
{

	return (apfs_sys_group);
}

/*
 * The UUID of a mount of the Apple root's (darwin_apfs_sys_device), in u;
 * false for any other mount.
 */
bool
darwin_apfs_sys_uuid(struct thread *td, const struct statfs *sf,
    uint8_t u[16])
{
	const char *dev, *s;
	u_int i, n;
	int hi, lo;

	if ((dev = darwin_apfs_sys_device(td, sf)) == NULL)
		return (false);
	for (i = 0; i < nitems(apfs_sys_volumes); i++)
		if (strcmp(apfs_sys_volumes[i].dev, dev) == 0)
			break;
	if (i == nitems(apfs_sys_volumes) || apfs_sys_uuid[i][0] == '\0')
		return (false);
	for (s = apfs_sys_uuid[i], n = 0; *s != '\0' && n < 16; s++) {
		if (*s == '-')
			continue;
		hi = s[0] <= '9' ? s[0] - '0' : s[0] - 'A' + 10;
		lo = s[1] <= '9' ? s[1] - '0' : s[1] - 'A' + 10;
		u[n++] = hi << 4 | lo;
		s++;
	}
	return (n == 16);
}

/*
 * A mount of the Apple root's, as Darwin names it (statfs): the jail's root
 * mount is the System volume; a mount where a Mac mounts a volume (its ZFS
 * dataset), that volume; a nullfs of anything below the Data volume's path
 * (the firmlinks), Data.  Returns the device ("/dev/disk3s1") or NULL for
 * others.  sf is the jail's view (prison_enforce_statfs: its root is "/").
 */
const char *
darwin_apfs_sys_device(struct thread *td, const struct statfs *sf)
{
	struct prison *pr = td->td_ucred->cr_prison;
	const char *rel, *p;
	size_t len;
	u_int i;

	if (!jailed(td->td_ucred))
		return (NULL);
	if (strcmp(sf->f_fstypename, "nullfs") != 0) {
		for (i = 0; i < nitems(apfs_sys_volumes); i++)
			if (apfs_sys_volumes[i].path != NULL &&
			    strcmp(sf->f_mntonname,
			    apfs_sys_volumes[i].path) == 0)
				return (apfs_sys_volumes[i].dev);
		return (NULL);
	}
	len = strlen(pr->pr_path);
	if (strncmp(sf->f_mntfromname, pr->pr_path, len) != 0)
		return (NULL);
	rel = sf->f_mntfromname + len;
	p = apfs_sys_volumes[SYS_DATA].path;
	if (strncmp(rel, p, strlen(p)) == 0 && rel[strlen(p)] == '/')
		return (apfs_sys_volumes[SYS_DATA].dev);
	return (NULL);
}

/*
 * The same mount's volume name ("Macintosh HD" for the System volume,
 * "Macintosh HD - Data" for Data and its firmlinks), or NULL: what the
 * Finder shows for the startup disk, which was "/", the mount point's
 * last name.
 */
const char *
darwin_apfs_sys_name(struct thread *td, const struct statfs *sf)
{
	const char *dev = darwin_apfs_sys_device(td, sf);
	u_int i;

	if (dev == NULL)
		return (NULL);
	for (i = 0; i < nitems(apfs_sys_volumes); i++)
		if (strcmp(dev, apfs_sys_volumes[i].dev) == 0)
			return (apfs_sys_volumes[i].name);
	return (NULL);
}

/* Whether dev ("/dev/disk3s4") is a volume of the system's container. */
bool
darwin_apfs_sys_volume(const char *dev)
{
	u_int i;

	for (i = 0; i < nitems(apfs_sys_volumes); i++)
		if (strcmp(dev, apfs_sys_volumes[i].dev) == 0)
			return (true);
	return (false);
}

/* After iokit_registry_reset has closed the connections and the entries. */
void
darwin_apfs_fini(void)
{
	struct apfs_container *ct;

	while ((ct = LIST_FIRST(&apfs_containers)) != NULL) {
		LIST_REMOVE(ct, link);
		free(ct, M_DARWIN_APFS);
	}
}
