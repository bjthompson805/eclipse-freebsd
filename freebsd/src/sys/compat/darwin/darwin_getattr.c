/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * getattrlist (220), fgetattrlist (228), getattrlistat (476) and
 * getattrlistbulk (461), as xnu answers them (xnu-12377
 * bsd/vfs/vfs_attrlist.c: getattrlist_internal, vfs_attr_pack_internal,
 * attr_pack_common/_dir/_file/_common_extended, getvolattrlist,
 * getattrlistbulk and readdirattr).
 *
 * The buffer: a uint32_t length, then the attribute_set_t of what was
 * returned when ATTR_CMN_RETURNED_ATTRS is asked for, then the fixed-size
 * attributes (each padded to 4 bytes) in xnu's order -- ATTR_CMN_ERROR
 * first, the rest by bit, then directory or file attributes, then the
 * common extended ones (FSOPT_ATTR_CMN_EXTENDED); volume requests have
 * their own order -- and after them the variable-size data (names, paths)
 * that attrreference_t entries point at. The length is the whole result;
 * as much as fits in the caller's buffer is copied out.
 *
 * Validation is xnu's: bitmapcount, the attribute tables (an unknown bit is
 * EINVAL), volume attributes alone (with common ones; ATTR_VOL_INFO is
 * optional), GEN_COUNT/DOCUMENT_ID and the common extended attributes only
 * with FSOPT_ATTR_CMN_EXTENDED, FSOPT_PACK_INVAL_ATTRS only with
 * ATTR_CMN_RETURNED_ATTRS, a buffer under 4 bytes ERANGE, a result over
 * ATTR_MAX_BUFFER ENOMEM. Volume requests answer for the mount's root.
 *
 * What FreeBSD's file systems don't have (document IDs, generation counts,
 * added time, protection classes, clone IDs, backup time, ACLs and their
 * UUIDs, the volume signature, file and directory counts, quotas): xnu
 * would answer EINVAL to a caller that didn't ask for
 * ATTR_CMN_RETURNED_ATTRS. Here they are packed with xnu's default value and
 * left out of the returned set, as xnu does under FSOPT_PACK_INVAL_ATTRS,
 * and left out of the buffer altogether for a caller who asked for
 * ATTR_CMN_RETURNED_ATTRS without it (xnu's getattrlist_fixupattrs) -- my
 * choice: Apple's userland is written against APFS, which has them all.
 *
 * Values, where xnu has no direct counterpart here (my choices):
 *  - DEVID is va_fsid and FSID the mount's f_fsid, as stat64 and statfs64
 *    report them; object IDs are the 64-bit file IDs (the volumes say
 *    VOL_CAP_FMT_64BIT_OBJECT_IDS); a mount root's parent ID is 1 (APFS and
 *    HFS's root parent).
 *  - NAME and the parent come from the name cache or the file system
 *    (vn_vptocnp); a mount root is named by its mount point, "/" for the
 *    root. FULLPATH is the path as the caller sees it (darwin_path_view).
 *  - OBJTAG is xnu's tag for the same file system type (ZFS, UFS, NFS, ...),
 *    VT_OTHER for the rest.
 *  - Finder info and the resource fork are the com.apple.FinderInfo and
 *    com.apple.ResourceFork extended attributes (user namespace, as
 *    darwin_xattr.c and darwin_setattr.c keep them).
 *  - The volume's name is its mount point's last component; its UUID is
 *    made from the fsid and type (FreeBSD's mounts have none), stable while
 *    mounted; its FSTYPE, FSTYPENAME, MOUNTEDDEVICE and MOUNTFLAGS are as
 *    statfs64 gives them (FreeBSD's type number; "apfs" and the APFS
 *    device for the Apple root's volumes and darwin.ko's disks).
 * FSOPT_NOFOLLOW_ANY acts as FSOPT_NOFOLLOW (FreeBSD's namei has no
 * "no symlink anywhere"); FSOPT_RESOLVE_BENEATH is RBENEATH.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/capsicum.h>
#include <sys/dirent.h>
#include <sys/endian.h>
#include <sys/extattr.h>
#include <sys/fcntl.h>
#include <sys/file.h>
#include <sys/jail.h>
#include <sys/malloc.h>
#include <sys/mount.h>
#include <sys/namei.h>
#include <sys/proc.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/unistd.h>
#include <sys/vnode.h>

#include <compat/darwin/darwin.h>

static MALLOC_DEFINE(M_DARWIN_GA, "darwin_getattr", "Darwin getattrlist");

/* SDK sys/attr.h */
#define	D_ATTR_BIT_MAP_COUNT		5
#define	D_ATTR_MAX_BUFFER		8192

#define	D_FSOPT_NOFOLLOW		0x00000001
#define	D_FSOPT_PACK_INVAL_ATTRS	0x00000008
#define	D_FSOPT_ATTR_CMN_EXTENDED	0x00000020
#define	D_FSOPT_LIST_SNAPSHOT		0x00000040	/* attr_private.h */
#define	D_FSOPT_NOFOLLOW_ANY		0x00000800
#define	D_FSOPT_RESOLVE_BENEATH		0x00001000

#define	D_ATTR_CMN_NAME			0x00000001
#define	D_ATTR_CMN_DEVID		0x00000002
#define	D_ATTR_CMN_FSID			0x00000004
#define	D_ATTR_CMN_OBJTYPE		0x00000008
#define	D_ATTR_CMN_OBJTAG		0x00000010
#define	D_ATTR_CMN_OBJID		0x00000020
#define	D_ATTR_CMN_OBJPERMANENTID	0x00000040
#define	D_ATTR_CMN_PAROBJID		0x00000080
#define	D_ATTR_CMN_SCRIPT		0x00000100
#define	D_ATTR_CMN_CRTIME		0x00000200
#define	D_ATTR_CMN_MODTIME		0x00000400
#define	D_ATTR_CMN_CHGTIME		0x00000800
#define	D_ATTR_CMN_ACCTIME		0x00001000
#define	D_ATTR_CMN_BKUPTIME		0x00002000
#define	D_ATTR_CMN_FNDRINFO		0x00004000
#define	D_ATTR_CMN_OWNERID		0x00008000
#define	D_ATTR_CMN_GRPID		0x00010000
#define	D_ATTR_CMN_ACCESSMASK		0x00020000
#define	D_ATTR_CMN_FLAGS		0x00040000
#define	D_ATTR_CMN_GEN_COUNT		0x00080000
#define	D_ATTR_CMN_DOCUMENT_ID		0x00100000
#define	D_ATTR_CMN_USERACCESS		0x00200000
#define	D_ATTR_CMN_EXTENDED_SECURITY	0x00400000
#define	D_ATTR_CMN_UUID			0x00800000
#define	D_ATTR_CMN_GRPUUID		0x01000000
#define	D_ATTR_CMN_FILEID		0x02000000
#define	D_ATTR_CMN_PARENTID		0x04000000
#define	D_ATTR_CMN_FULLPATH		0x08000000
#define	D_ATTR_CMN_ADDEDTIME		0x10000000
#define	D_ATTR_CMN_ERROR		0x20000000
#define	D_ATTR_CMN_DATA_PROTECT_FLAGS	0x40000000
#define	D_ATTR_CMN_RETURNED_ATTRS	0x80000000
#define	D_ATTR_BULK_REQUIRED	(D_ATTR_CMN_NAME | D_ATTR_CMN_RETURNED_ATTRS)
/* xnu's getvolattrlist_common_tab, and what it refuses without RETURNED_ATTRS */
#define	D_ATTR_CMN_VOL_TAB		0xA7E7FFFF
#define	D_ATTR_CMN_VOL_INVALID		(D_ATTR_CMN_EXTENDED_SECURITY | \
	D_ATTR_CMN_UUID | D_ATTR_CMN_GRPUUID | D_ATTR_CMN_FILEID | \
	D_ATTR_CMN_PARENTID)

#define	D_ATTR_VOL_FSTYPE		0x00000001
#define	D_ATTR_VOL_SIGNATURE		0x00000002
#define	D_ATTR_VOL_SIZE			0x00000004
#define	D_ATTR_VOL_SPACEFREE		0x00000008
#define	D_ATTR_VOL_SPACEAVAIL		0x00000010
#define	D_ATTR_VOL_MINALLOCATION	0x00000020
#define	D_ATTR_VOL_ALLOCATIONCLUMP	0x00000040
#define	D_ATTR_VOL_IOBLOCKSIZE		0x00000080
#define	D_ATTR_VOL_OBJCOUNT		0x00000100
#define	D_ATTR_VOL_FILECOUNT		0x00000200
#define	D_ATTR_VOL_DIRCOUNT		0x00000400
#define	D_ATTR_VOL_MAXOBJCOUNT		0x00000800
#define	D_ATTR_VOL_MOUNTPOINT		0x00001000
#define	D_ATTR_VOL_NAME			0x00002000
#define	D_ATTR_VOL_MOUNTFLAGS		0x00004000
#define	D_ATTR_VOL_MOUNTEDDEVICE	0x00008000
#define	D_ATTR_VOL_ENCODINGSUSED	0x00010000
#define	D_ATTR_VOL_CAPABILITIES		0x00020000
#define	D_ATTR_VOL_UUID			0x00040000
#define	D_ATTR_VOL_MOUNTEXTFLAGS	0x00080000
#define	D_ATTR_VOL_FSTYPENAME		0x00100000
#define	D_ATTR_VOL_FSSUBTYPE		0x00200000
#define	D_ATTR_VOL_OWNER		0x00400000
#define	D_ATTR_VOL_SPACEUSED		0x00800000
#define	D_ATTR_VOL_QUOTA_SIZE		0x10000000
#define	D_ATTR_VOL_RESERVED_SIZE	0x20000000
#define	D_ATTR_VOL_ATTRIBUTES		0x40000000
#define	D_ATTR_VOL_INFO			0x80000000
#define	D_ATTR_VOL_TAB			0xF0FFFFFF

#define	D_ATTR_DIR_LINKCOUNT		0x00000001
#define	D_ATTR_DIR_ENTRYCOUNT		0x00000002
#define	D_ATTR_DIR_MOUNTSTATUS		0x00000004
#define	D_ATTR_DIR_ALLOCSIZE		0x00000008
#define	D_ATTR_DIR_IOBLOCKSIZE		0x00000010
#define	D_ATTR_DIR_DATALENGTH		0x00000020
#define	D_ATTR_DIR_TAB			0x0000003F
#define	D_DIR_MNTSTATUS_MNTPOINT	0x00000001

#define	D_ATTR_FILE_LINKCOUNT		0x00000001
#define	D_ATTR_FILE_TOTALSIZE		0x00000002
#define	D_ATTR_FILE_ALLOCSIZE		0x00000004
#define	D_ATTR_FILE_IOBLOCKSIZE		0x00000008
#define	D_ATTR_FILE_CLUMPSIZE		0x00000010
#define	D_ATTR_FILE_DEVTYPE		0x00000020
#define	D_ATTR_FILE_DATALENGTH		0x00000200
#define	D_ATTR_FILE_DATAALLOCSIZE	0x00000400
#define	D_ATTR_FILE_RSRCLENGTH		0x00001000
#define	D_ATTR_FILE_RSRCALLOCSIZE	0x00002000
#define	D_ATTR_FILE_TAB			0x0000363F

#define	D_ATTR_FORK_VALIDMASK		0x00000003
#define	D_ATTR_CMNEXT_RELPATH		0x00000004
#define	D_ATTR_CMNEXT_PRIVATESIZE	0x00000008
#define	D_ATTR_CMNEXT_LINKID		0x00000010
#define	D_ATTR_CMNEXT_NOFIRMLINKPATH	0x00000020
#define	D_ATTR_CMNEXT_REALDEVID		0x00000040
#define	D_ATTR_CMNEXT_REALFSID		0x00000080
#define	D_ATTR_CMNEXT_CLONEID		0x00000100
#define	D_ATTR_CMNEXT_EXT_FLAGS		0x00000200
#define	D_ATTR_CMNEXT_RECURSIVE_GENCOUNT 0x00000400
#define	D_ATTR_CMNEXT_ATTRIBUTION_TAG	0x00000800
#define	D_ATTR_CMNEXT_CLONE_REFCNT	0x00001000
#define	D_ATTR_CMNEXT_VALIDMASK		0x00001FFC

/* What this getattrlist answers for real (ATTR_VOL_ATTRIBUTES) */
#define	D_GA_CMN_VALID	(D_ATTR_CMN_NAME | D_ATTR_CMN_DEVID | \
	D_ATTR_CMN_FSID | D_ATTR_CMN_OBJTYPE | D_ATTR_CMN_OBJTAG | \
	D_ATTR_CMN_OBJID | D_ATTR_CMN_OBJPERMANENTID | D_ATTR_CMN_PAROBJID | \
	D_ATTR_CMN_CRTIME | D_ATTR_CMN_MODTIME | D_ATTR_CMN_CHGTIME | \
	D_ATTR_CMN_ACCTIME | D_ATTR_CMN_FNDRINFO | D_ATTR_CMN_OWNERID | \
	D_ATTR_CMN_GRPID | D_ATTR_CMN_ACCESSMASK | D_ATTR_CMN_FLAGS | \
	D_ATTR_CMN_USERACCESS | D_ATTR_CMN_FILEID | D_ATTR_CMN_PARENTID | \
	D_ATTR_CMN_FULLPATH | D_ATTR_CMN_RETURNED_ATTRS)
#define	D_GA_VOL_VALID	(D_ATTR_VOL_FSTYPE | D_ATTR_VOL_SIZE | \
	D_ATTR_VOL_SPACEFREE | D_ATTR_VOL_SPACEAVAIL | \
	D_ATTR_VOL_MINALLOCATION | D_ATTR_VOL_ALLOCATIONCLUMP | \
	D_ATTR_VOL_IOBLOCKSIZE | D_ATTR_VOL_OBJCOUNT | \
	D_ATTR_VOL_MAXOBJCOUNT | D_ATTR_VOL_MOUNTPOINT | D_ATTR_VOL_NAME | \
	D_ATTR_VOL_MOUNTFLAGS | D_ATTR_VOL_MOUNTEDDEVICE | \
	D_ATTR_VOL_CAPABILITIES | D_ATTR_VOL_UUID | \
	D_ATTR_VOL_MOUNTEXTFLAGS | D_ATTR_VOL_FSTYPENAME | \
	D_ATTR_VOL_FSSUBTYPE | D_ATTR_VOL_OWNER | D_ATTR_VOL_SPACEUSED | \
	D_ATTR_VOL_ATTRIBUTES | D_ATTR_VOL_INFO)
#define	D_GA_DIR_VALID	D_ATTR_DIR_TAB
#define	D_GA_FILE_VALID	(D_ATTR_FILE_LINKCOUNT | D_ATTR_FILE_TOTALSIZE | \
	D_ATTR_FILE_ALLOCSIZE | D_ATTR_FILE_IOBLOCKSIZE | \
	D_ATTR_FILE_DEVTYPE | D_ATTR_FILE_DATALENGTH | \
	D_ATTR_FILE_DATAALLOCSIZE | D_ATTR_FILE_RSRCLENGTH | \
	D_ATTR_FILE_RSRCALLOCSIZE)
#define	D_GA_CMNEXT_VALID (D_ATTR_CMNEXT_RELPATH | D_ATTR_CMNEXT_LINKID | \
	D_ATTR_CMNEXT_NOFIRMLINKPATH | D_ATTR_CMNEXT_REALDEVID | \
	D_ATTR_CMNEXT_REALFSID)

/* vol_capabilities_attr_t: SDK sys/attr.h */
#define	D_VOL_CAP_FMT_PERSISTENTOBJECTIDS 0x00000001
#define	D_VOL_CAP_FMT_SYMBOLICLINKS	0x00000002
#define	D_VOL_CAP_FMT_HARDLINKS		0x00000004
#define	D_VOL_CAP_FMT_JOURNAL		0x00000008
#define	D_VOL_CAP_FMT_JOURNAL_ACTIVE	0x00000010
#define	D_VOL_CAP_FMT_SPARSE_FILES	0x00000040
#define	D_VOL_CAP_FMT_ZERO_RUNS		0x00000080
#define	D_VOL_CAP_FMT_CASE_SENSITIVE	0x00000100
#define	D_VOL_CAP_FMT_CASE_PRESERVING	0x00000200
#define	D_VOL_CAP_FMT_FAST_STATFS	0x00000400
#define	D_VOL_CAP_FMT_2TB_FILESIZE	0x00000800
#define	D_VOL_CAP_FMT_HIDDEN_FILES	0x00002000
#define	D_VOL_CAP_FMT_PATH_FROM_ID	0x00004000
#define	D_VOL_CAP_FMT_64BIT_OBJECT_IDS	0x00020000
#define	D_VOL_CAP_FMT_ALL		0x07FFFFFF
#define	D_VOL_CAP_INT_ATTRLIST		0x00000002
#define	D_VOL_CAP_INT_ADVLOCK		0x00000100
#define	D_VOL_CAP_INT_FLOCK		0x00000200
#define	D_VOL_CAP_INT_USERACCESS	0x00000800
#define	D_VOL_CAP_INT_EXTENDED_ATTR	0x00004000
#define	D_VOL_CAP_INT_BARRIERFSYNC	0x01000000
#define	D_VOL_CAP_INT_ALL		0x01FF7FFF

/* xnu's enum vtagtype (bsd/sys/vnode.h) */
#define	D_VT_UFS	1
#define	D_VT_NFS	2
#define	D_VT_MSDOSFS	4
#define	D_VT_FDESC	7
#define	D_VT_NULL	9
#define	D_VT_PROCFS	12
#define	D_VT_ISOFS	14
#define	D_VT_ZFS	17
#define	D_VT_DEVFS	18
#define	D_VT_UDF	20
#define	D_VT_CIFS	23
#define	D_VT_OTHER	24

#define	D_TEXTENCODING_MACUNICODE	0x7e
#define	D_FINDERINFO_NAME	"com.apple.FinderInfo"
#define	D_RESOURCEFORK_NAME	"com.apple.ResourceFork"

/* Darwin's R_OK, W_OK, X_OK are FreeBSD's */
CTASSERT(R_OK == 4 && W_OK == 2 && X_OK == 1);

enum { G_CMN, G_VOL, G_DIR, G_FILE, G_FORK, G_COUNT };

struct d_galist {
	uint16_t	bitmapcount;
	uint16_t	reserved;
	uint32_t	attrs[G_COUNT];
};

struct d_gattrref {
	int32_t		attr_dataoffset;
	uint32_t	attr_length;
};

struct d_gtimespec {
	int64_t		tv_sec;
	int64_t		tv_nsec;
};

/* How an attribute's value stands (xnu's three packing cases). */
enum gval {
	GV_VALID,	/* packed and returned */
	GV_SOFT,	/* packed unless left out, returned when packed */
	GV_INVALID	/* a default packed unless left out, never returned */
};

/*
 * The result buffer. Packing runs twice over the same values: first with
 * base NULL to measure the fixed and variable parts, then into a buffer of
 * that size.
 */
struct gab {
	char		*base;
	size_t		fixed;		/* fixed cursor */
	size_t		fixedsize;	/* where the variable part starts */
	size_t		var;		/* variable bytes so far */
	uint32_t	actual[G_COUNT];
	bool		omit;		/* RETURNED_ATTRS without PACK_INVAL */
};

static void
gab_fixed(struct gab *ab, const void *p, size_t len, int g, uint32_t bit,
    enum gval v)
{

	if (v != GV_VALID && ab->omit)
		return;
	if (ab->base != NULL)
		memcpy(ab->base + ab->fixed, p, len);
	ab->fixed += roundup2(len, 4);
	if (v != GV_INVALID)
		ab->actual[g] |= bit;
}

#define	GAB_VAL(ab, x, g, bit, v) do {					\
	__typeof(x) _x = (x);						\
	gab_fixed((ab), &_x, sizeof(_x), (g), (bit), (v));		\
} while (0)

/* A variable-size attribute: len bytes at p (a string's len counts its NUL). */
static void
gab_var(struct gab *ab, const void *p, size_t len, int g, uint32_t bit,
    enum gval v)
{
	struct d_gattrref ar;

	if (v != GV_VALID && ab->omit)
		return;
	if (ab->base != NULL) {
		ar.attr_dataoffset = (int32_t)(ab->fixedsize + ab->var -
		    ab->fixed);
		ar.attr_length = (uint32_t)len;
		memcpy(ab->base + ab->fixed, &ar, sizeof(ar));
		if (len != 0)
			memcpy(ab->base + ab->fixedsize + ab->var, p, len);
	}
	ab->fixed += sizeof(ar);
	ab->var += roundup2(len, 4);
	if (v != GV_INVALID)
		ab->actual[g] |= bit;
}

static void
gab_str(struct gab *ab, const char *s, int g, uint32_t bit, enum gval v)
{

	gab_var(ab, s, strlen(s) + 1, g, bit, v);
}

/* Everything one request needs, gathered before packing. */
struct ginfo {
	uint32_t	req[G_COUNT];
	bool		volume;
	struct vattr	va;
	__enum_uint8(vtype) vtype;
	struct mount	*mp;
	struct statfs	*sf;		/* volume requests */
	int32_t		fsid[2];
	uint32_t	tag;
	const char	*name;
	char		namebuf[NAME_MAX + 1];
	uint64_t	parentid;
	bool		parent_ok;
	char		*path, *pathfree;	/* FULLPATH, NOFIRMLINKPATH */
	char		*relpath, *relfree;	/* RELPATH */
	uint32_t	access;
	uint8_t		finfo[32];
	bool		finfo_ok;
	uint64_t	rsrclen, rsrcalloc;
	uint32_t	entries;
	uint32_t	mntstatus;
	bool		case_sensitive;
	char		volname[MNAMELEN];
};

static uint32_t
gi_tag(const char *fstype)
{
	static const struct {
		const char	*name;
		uint32_t	tag;
	} tags[] = {
		{ "ufs", D_VT_UFS }, { "nfs", D_VT_NFS },
		{ "msdosfs", D_VT_MSDOSFS }, { "fdescfs", D_VT_FDESC },
		{ "nullfs", D_VT_NULL }, { "procfs", D_VT_PROCFS },
		{ "cd9660", D_VT_ISOFS }, { "zfs", D_VT_ZFS },
		{ "devfs", D_VT_DEVFS }, { "udf", D_VT_UDF },
		{ "smbfs", D_VT_CIFS },
	};
	int i;

	for (i = 0; i < nitems(tags); i++)
		if (strcmp(fstype, tags[i].name) == 0)
			return (tags[i].tag);
	return (D_VT_OTHER);
}

static void
gi_time(struct d_gtimespec *d, const struct timespec *ts)
{

	d->tv_sec = ts->tv_sec;
	d->tv_nsec = ts->tv_nsec;
}

/* The entries of a directory, without . and .. (ATTR_DIR_ENTRYCOUNT). */
static int
gi_count_entries(struct vnode *vp, struct ucred *cred, uint32_t *np)
{
	const size_t bsize = 8192;
	struct dirent *dp;
	struct iovec iov;
	struct uio uio;
	char *buf, *p;
	off_t off = 0;
	uint32_t n = 0;
	int eof = 0, error = 0;
	size_t len;

	buf = malloc(bsize, M_DARWIN_GA, M_WAITOK);
	while (!eof) {
		iov.iov_base = buf;
		iov.iov_len = bsize;
		uio.uio_iov = &iov;
		uio.uio_iovcnt = 1;
		uio.uio_offset = off;
		uio.uio_resid = bsize;
		uio.uio_segflg = UIO_SYSSPACE;
		uio.uio_rw = UIO_READ;
		uio.uio_td = curthread;
		error = VOP_READDIR(vp, &uio, cred, &eof, NULL, NULL);
		if (error != 0)
			break;
		len = bsize - uio.uio_resid;
		if (len == 0)
			break;
		for (p = buf; p < buf + len; p += dp->d_reclen) {
			dp = (struct dirent *)p;
			if (dp->d_reclen == 0)
				goto out;
			if (dp->d_fileno == 0 || dp->d_type == DT_WHT)
				continue;
			if (dp->d_name[0] == '.' && (dp->d_namlen == 1 ||
			    (dp->d_namlen == 2 && dp->d_name[1] == '.')))
				continue;
			n++;
		}
		off = uio.uio_offset;
	}
out:
	free(buf, M_DARWIN_GA);
	*np = n;
	return (error);
}

/* A named extended attribute's size, 0 when there is none. */
static uint64_t
gi_xattr_size(struct vnode *vp, const char *name)
{
	size_t size = 0;

	if (VOP_GETEXTATTR(vp, EXTATTR_NAMESPACE_USER, name, NULL, &size,
	    NOCRED, curthread) != 0)
		return (0);
	return (size);
}

/*
 * What needs the vnode locked: its attributes, the caller's access, the
 * Finder info and resource fork, the directory's entries, the case
 * sensitivity.
 */
static int
gi_locked(struct ginfo *gi, struct vnode *vp, struct thread *td)
{
	struct ucred *cred = td->td_ucred;
	long pc;
	int buflen, error;

	if (VN_IS_DOOMED(vp))
		return (EBADF);
	error = VOP_GETATTR(vp, &gi->va, cred);
	if (error != 0)
		return (error);
	gi->vtype = vp->v_type;

	if (gi->req[G_CMN] & D_ATTR_CMN_USERACCESS) {
		gi->access = 0;
		if (VOP_ACCESS(vp, VREAD, cred, td) == 0)
			gi->access |= R_OK;
		if (VOP_ACCESS(vp, VWRITE, cred, td) == 0)
			gi->access |= W_OK;
		if (VOP_ACCESS(vp, VEXEC, cred, td) == 0)
			gi->access |= X_OK;
	}
	if (!gi->volume && (gi->req[G_CMN] & D_ATTR_CMN_FNDRINFO)) {
		buflen = sizeof(gi->finfo);
		gi->finfo_ok = vn_extattr_get(vp, IO_NODELOCKED,
		    EXTATTR_NAMESPACE_USER, D_FINDERINFO_NAME, &buflen,
		    (char *)gi->finfo, td) == 0;
		if (!gi->finfo_ok)
			memset(gi->finfo, 0, sizeof(gi->finfo));
		else if (buflen < (int)sizeof(gi->finfo))
			memset(gi->finfo + buflen, 0,
			    sizeof(gi->finfo) - buflen);
	}
	if (!gi->volume && gi->vtype != VDIR &&
	    (gi->req[G_FILE] & (D_ATTR_FILE_TOTALSIZE |
	    D_ATTR_FILE_ALLOCSIZE | D_ATTR_FILE_RSRCLENGTH |
	    D_ATTR_FILE_RSRCALLOCSIZE))) {
		gi->rsrclen = gi_xattr_size(vp, D_RESOURCEFORK_NAME);
		gi->rsrcalloc = roundup(gi->rsrclen,
		    MAX(gi->mp->mnt_stat.f_bsize, 1));
	}
	if (!gi->volume && gi->vtype == VDIR &&
	    (gi->req[G_DIR] & D_ATTR_DIR_ENTRYCOUNT)) {
		error = gi_count_entries(vp, cred, &gi->entries);
		if (error != 0)
			return (error);
	}
	if (gi->volume && (gi->req[G_VOL] & D_ATTR_VOL_CAPABILITIES)) {
		if (VOP_PATHCONF(vp, _PC_CASE_INSENSITIVE, &pc) != 0)
			pc = 0;
		gi->case_sensitive = pc == 0;
	}
	/* (a firmlink's top is a directory of its volume: no mount point) */
	gi->mntstatus = ((vp->v_vflag & VV_ROOT) != 0 &&
	    !darwin_firmlink(td, vp->v_mount)) ||
	    vp->v_mountedhere != NULL ? D_DIR_MNTSTATUS_MNTPOINT : 0;
	return (0);
}

/* The last component of a path, or "/" for "/". */
static void
gi_lastname(const char *path, char *buf, size_t size)
{
	const char *s, *e;

	e = path + strlen(path);
	while (e > path + 1 && e[-1] == '/')
		e--;
	s = e;
	while (s > path && s[-1] != '/')
		s--;
	if (s == e)	/* "/" */
		strlcpy(buf, "/", size);
	else
		strlcpy(buf, s, MIN(size, (size_t)(e - s) + 1));
}

/*
 * A volume's name, from its mount as the caller sees it (sf): an Apple
 * root volume's own (darwin_apfs_sys_name), or else the mount point's last
 * name.
 */
static void
gi_volname(struct thread *td, const struct statfs *sf, char *buf, size_t size)
{
	const char *name = darwin_apfs_sys_name(td, sf);

	if (name != NULL)
		strlcpy(buf, name, size);
	else
		gi_lastname(darwin_path_view(sf->f_mntonname), buf, size);
}

/*
 * The name of a mount's root directory, as in xnu (calc_varsize): that of
 * "/" is its volume's name, any other's is its mount point's last name.  The
 * Data volume's root is "Data": as "Macintosh HD - Data", CoreFoundation's
 * paths and bookmarks of what is on it led nowhere (the Dock's Downloads was
 * a question mark).  A firmlink's top is a directory of its volume, with its
 * own name (/Users is "Users": named as the Data volume, opendirectoryd and
 * tccd gave up at their start).
 */
static void
gi_mountname(struct thread *td, struct mount *mp, char *buf, size_t size)
{
	struct statfs *sf;

	if (!jailed(td->td_ucred) || darwin_firmlink(td, mp)) {
		gi_lastname(darwin_path_view(mp->mnt_stat.f_mntonname), buf,
		    size);
		return;
	}
	sf = malloc(sizeof(*sf), M_TEMP, M_WAITOK);
	*sf = mp->mnt_stat;
	prison_enforce_statfs(td->td_ucred, mp, sf);
	if (strcmp(darwin_path_view(sf->f_mntonname), "/") == 0)
		gi_volname(td, sf, buf, size);
	else
		gi_lastname(darwin_path_view(sf->f_mntonname), buf, size);
	free(sf, M_TEMP);
}

/*
 * What needs the vnode unlocked (and referenced): its name and parent
 * (vn_vptocnp), its paths.  A name or parent already set (getattrlistbulk:
 * the directory entry's) is kept.
 */
static int
gi_unlocked(struct ginfo *gi, struct vnode *vp, struct thread *td)
{
	struct vnode *dvp;
	struct vattr dva;
	size_t len;
	char *gpath, *gfree;
	const char *mnt;
	bool want_name = (gi->req[G_CMN] & D_ATTR_CMN_NAME) && gi->name == NULL;
	int error;

	if (want_name) {
		if ((vp->v_vflag & VV_ROOT) != 0) {
			gi_mountname(td, vp->v_mount, gi->namebuf,
			    sizeof(gi->namebuf));
			gi->name = gi->namebuf;
		} else {
			gi->name = "";
		}
	}
	if (gi->parent_ok) {
		/* given */
	} else if ((vp->v_vflag & VV_ROOT) != 0 &&
	    darwin_firmlink(td, vp->v_mount)) {
		/* a firmlink's top: a directory in its volume's root (2) */
		gi->parentid = 2;
		gi->parent_ok = true;
	} else if ((vp->v_vflag & VV_ROOT) != 0) {
		gi->parentid = 1;	/* APFS and HFS's root parent */
		gi->parent_ok = true;
	} else if (want_name || (gi->req[G_CMN] & (D_ATTR_CMN_PAROBJID |
	    D_ATTR_CMN_PARENTID))) {
		/* vn_vptocnp consumes a reference and returns the parent's */
		len = sizeof(gi->namebuf) - 1;
		dvp = vp;
		vref(dvp);
		if (vn_vptocnp(&dvp, gi->namebuf, &len) == 0) {
			size_t nlen = sizeof(gi->namebuf) - 1 - len;

			memmove(gi->namebuf, gi->namebuf + len, nlen);
			gi->namebuf[nlen] = '\0';
			if (want_name)
				gi->name = gi->namebuf;
			vn_lock(dvp, LK_SHARED | LK_RETRY);
			if (VOP_GETATTR(dvp, &dva, td->td_ucred) == 0) {
				gi->parentid = darwin_fileid(vp->v_mount,
				    dva.va_fileid);
				gi->parent_ok = true;
			}
			vput(dvp);
		}
	}
	if ((gi->req[G_CMN] & D_ATTR_CMN_FULLPATH) ||
	    (gi->req[G_FORK] & D_ATTR_CMNEXT_NOFIRMLINKPATH)) {
		error = vn_fullpath(vp, &gi->path, &gi->pathfree);
		if (error != 0)
			return (error);
		gi->path = __DECONST(char *, darwin_path_view(gi->path));
	}
	if (gi->req[G_FORK] & D_ATTR_CMNEXT_RELPATH) {
		/*
		 * Relative to the volume: the global path past the mount
		 * point.  A firmlink's file is on the Data volume, under the
		 * directory the firmlink is of (its nullfs mount's source):
		 * "/Library/Caches", not "/Caches" past the firmlink's own
		 * mount point.
		 */
		struct mount *mp = vp->v_mount;
		const char *dir = "";

		error = vn_fullpath_global(vp, &gpath, &gfree);
		if (error != 0)
			return (error);
		mnt = mp->mnt_stat.f_mntonname;
		len = strlen(mnt);
		if (strcmp(mnt, "/") != 0 && strncmp(gpath, mnt, len) == 0 &&
		    (gpath[len] == '/' || gpath[len] == '\0'))
			gpath += len;
		if (darwin_firmlink(td, mp)) {
			mnt = darwin_firmlink_volume(td, mp)->mnt_stat.f_mntonname;
			dir = mp->mnt_stat.f_mntfromname;
			len = strlen(mnt);
			if (strcmp(mnt, "/") != 0 && strncmp(dir, mnt, len) == 0 &&
			    dir[len] == '/')
				dir += len;
			else
				dir = "";
		}
		gi->relfree = malloc(MAXPATHLEN, M_TEMP, M_WAITOK);
		snprintf(gi->relfree, MAXPATHLEN, "%s%s", dir, gpath);
		free(gfree, M_TEMP);
		gi->relpath = *gi->relfree == '\0' ? "/" : gi->relfree;
	}
	return (0);
}

/* The file (or directory) attributes, in xnu's order. */
static void
gi_pack(struct gab *ab, struct ginfo *gi, bool use_fork)
{
	const uint32_t *r = gi->req;
	struct vattr *va = &gi->va;
	struct d_gtimespec ts, zt = { 0, 0 };
	uint64_t fid = darwin_fileid(gi->mp, va->va_fileid), zero = 0;
	uint32_t mode, isdir = gi->vtype == VDIR;
	int32_t fsid[2] = { gi->fsid[0], gi->fsid[1] };
	uint8_t nullguid[16] = { 0 };

	if (r[G_CMN] & D_ATTR_CMN_ERROR)
		GAB_VAL(ab, (uint32_t)0, G_CMN, D_ATTR_CMN_ERROR, GV_SOFT);
	if (r[G_CMN] & D_ATTR_CMN_NAME)
		gab_str(ab, gi->name, G_CMN, D_ATTR_CMN_NAME, GV_VALID);
	if (r[G_CMN] & D_ATTR_CMN_DEVID)
		GAB_VAL(ab, DARWIN_DEV(darwin_dev_view(curthread,
		    (uint32_t)va->va_fsid)), G_CMN, D_ATTR_CMN_DEVID, GV_VALID);
	if (r[G_CMN] & D_ATTR_CMN_FSID)
		gab_fixed(ab, fsid, sizeof(fsid), G_CMN, D_ATTR_CMN_FSID,
		    GV_VALID);
	if (r[G_CMN] & D_ATTR_CMN_OBJTYPE)
		GAB_VAL(ab, (uint32_t)(gi->vtype <= VFIFO ? gi->vtype : 0),
		    G_CMN, D_ATTR_CMN_OBJTYPE, GV_VALID);
	if (r[G_CMN] & D_ATTR_CMN_OBJTAG)
		GAB_VAL(ab, gi->tag, G_CMN, D_ATTR_CMN_OBJTAG, GV_VALID);
	if (r[G_CMN] & D_ATTR_CMN_OBJID)
		GAB_VAL(ab, fid, G_CMN, D_ATTR_CMN_OBJID, GV_VALID);
	if (r[G_CMN] & D_ATTR_CMN_OBJPERMANENTID)
		GAB_VAL(ab, fid, G_CMN, D_ATTR_CMN_OBJPERMANENTID, GV_VALID);
	if (r[G_CMN] & D_ATTR_CMN_PAROBJID)
		GAB_VAL(ab, gi->parentid, G_CMN, D_ATTR_CMN_PAROBJID,
		    gi->parent_ok ? GV_VALID : GV_INVALID);
	if (r[G_CMN] & D_ATTR_CMN_SCRIPT)
		GAB_VAL(ab, (uint32_t)D_TEXTENCODING_MACUNICODE, G_CMN,
		    D_ATTR_CMN_SCRIPT, GV_INVALID);
	if (r[G_CMN] & D_ATTR_CMN_CRTIME) {
		if (va->va_birthtime.tv_sec != VNOVAL) {
			gi_time(&ts, &va->va_birthtime);
			GAB_VAL(ab, ts, G_CMN, D_ATTR_CMN_CRTIME, GV_VALID);
		} else
			GAB_VAL(ab, zt, G_CMN, D_ATTR_CMN_CRTIME, GV_INVALID);
	}
	if (r[G_CMN] & D_ATTR_CMN_MODTIME) {
		gi_time(&ts, &va->va_mtime);
		GAB_VAL(ab, ts, G_CMN, D_ATTR_CMN_MODTIME, GV_VALID);
	}
	if (r[G_CMN] & D_ATTR_CMN_CHGTIME) {
		gi_time(&ts, &va->va_ctime);
		GAB_VAL(ab, ts, G_CMN, D_ATTR_CMN_CHGTIME, GV_VALID);
	}
	if (r[G_CMN] & D_ATTR_CMN_ACCTIME) {
		gi_time(&ts, &va->va_atime);
		GAB_VAL(ab, ts, G_CMN, D_ATTR_CMN_ACCTIME, GV_VALID);
	}
	if (r[G_CMN] & D_ATTR_CMN_BKUPTIME)
		GAB_VAL(ab, zt, G_CMN, D_ATTR_CMN_BKUPTIME, GV_INVALID);
	if (r[G_CMN] & D_ATTR_CMN_FNDRINFO)
		gab_fixed(ab, gi->finfo, sizeof(gi->finfo), G_CMN,
		    D_ATTR_CMN_FNDRINFO, gi->finfo_ok ? GV_VALID : GV_SOFT);
	if (r[G_CMN] & D_ATTR_CMN_OWNERID)
		GAB_VAL(ab, (uint32_t)va->va_uid, G_CMN, D_ATTR_CMN_OWNERID,
		    GV_VALID);
	if (r[G_CMN] & D_ATTR_CMN_GRPID)
		GAB_VAL(ab, (uint32_t)va->va_gid, G_CMN, D_ATTR_CMN_GRPID,
		    GV_VALID);
	if (r[G_CMN] & D_ATTR_CMN_ACCESSMASK) {
		mode = va->va_mode & ALLPERMS;
		switch (gi->vtype) {
		case VREG:	mode |= S_IFREG; break;
		case VDIR:	mode |= S_IFDIR; break;
		case VBLK:	mode |= S_IFBLK; break;
		case VCHR:	mode |= S_IFCHR; break;
		case VLNK:	mode |= S_IFLNK; break;
		case VSOCK:	mode |= S_IFSOCK; break;
		case VFIFO:	mode |= S_IFIFO; break;
		default:	break;
		}
		GAB_VAL(ab, mode, G_CMN, D_ATTR_CMN_ACCESSMASK, GV_VALID);
	}
	if (r[G_CMN] & D_ATTR_CMN_FLAGS)
		GAB_VAL(ab, darwin_flags_out(va->va_flags), G_CMN,
		    D_ATTR_CMN_FLAGS, GV_VALID);
	if (r[G_CMN] & D_ATTR_CMN_GEN_COUNT)
		GAB_VAL(ab, (uint32_t)0, G_CMN, D_ATTR_CMN_GEN_COUNT,
		    GV_INVALID);
	if (r[G_CMN] & D_ATTR_CMN_DOCUMENT_ID)
		GAB_VAL(ab, (uint32_t)0, G_CMN, D_ATTR_CMN_DOCUMENT_ID,
		    GV_INVALID);
	if (r[G_CMN] & D_ATTR_CMN_USERACCESS)
		GAB_VAL(ab, gi->access, G_CMN, D_ATTR_CMN_USERACCESS,
		    GV_VALID);
	if (r[G_CMN] & D_ATTR_CMN_EXTENDED_SECURITY)
		gab_var(ab, NULL, 0, G_CMN, D_ATTR_CMN_EXTENDED_SECURITY,
		    GV_INVALID);
	if (r[G_CMN] & D_ATTR_CMN_UUID)
		gab_fixed(ab, nullguid, sizeof(nullguid), G_CMN,
		    D_ATTR_CMN_UUID, GV_INVALID);
	if (r[G_CMN] & D_ATTR_CMN_GRPUUID)
		gab_fixed(ab, nullguid, sizeof(nullguid), G_CMN,
		    D_ATTR_CMN_GRPUUID, GV_INVALID);
	if (r[G_CMN] & D_ATTR_CMN_FILEID)
		GAB_VAL(ab, fid, G_CMN, D_ATTR_CMN_FILEID, GV_VALID);
	if (r[G_CMN] & D_ATTR_CMN_PARENTID)
		GAB_VAL(ab, gi->parentid, G_CMN, D_ATTR_CMN_PARENTID,
		    gi->parent_ok ? GV_VALID : GV_INVALID);
	if (r[G_CMN] & D_ATTR_CMN_FULLPATH)
	{
		/* through the firmlink, as F_GETPATH's */
		char *firm = darwin_firmlink_path(curthread, gi->path);

		gab_str(ab, firm != NULL ? firm : gi->path, G_CMN,
		    D_ATTR_CMN_FULLPATH, GV_VALID);
		free(firm, M_TEMP);
	}
	if (r[G_CMN] & D_ATTR_CMN_ADDEDTIME)
		GAB_VAL(ab, zt, G_CMN, D_ATTR_CMN_ADDEDTIME, GV_INVALID);
	if (r[G_CMN] & D_ATTR_CMN_DATA_PROTECT_FLAGS)
		GAB_VAL(ab, (uint32_t)0, G_CMN, D_ATTR_CMN_DATA_PROTECT_FLAGS,
		    GV_INVALID);

	if (isdir && r[G_DIR] != 0) {
		/* xnu's default when the file system has no count: 1 */
		if (r[G_DIR] & D_ATTR_DIR_LINKCOUNT)
			GAB_VAL(ab, (uint32_t)1, G_DIR, D_ATTR_DIR_LINKCOUNT,
			    GV_VALID);
		if (r[G_DIR] & D_ATTR_DIR_ENTRYCOUNT)
			GAB_VAL(ab, gi->entries, G_DIR, D_ATTR_DIR_ENTRYCOUNT,
			    GV_VALID);
		if (r[G_DIR] & D_ATTR_DIR_MOUNTSTATUS)
			GAB_VAL(ab, gi->mntstatus, G_DIR,
			    D_ATTR_DIR_MOUNTSTATUS, GV_VALID);
		if (r[G_DIR] & D_ATTR_DIR_ALLOCSIZE)
			GAB_VAL(ab, (uint64_t)va->va_bytes, G_DIR,
			    D_ATTR_DIR_ALLOCSIZE, GV_VALID);
		if (r[G_DIR] & D_ATTR_DIR_IOBLOCKSIZE)
			GAB_VAL(ab, (uint32_t)va->va_blocksize, G_DIR,
			    D_ATTR_DIR_IOBLOCKSIZE, GV_VALID);
		if (r[G_DIR] & D_ATTR_DIR_DATALENGTH)
			GAB_VAL(ab, (uint64_t)va->va_size, G_DIR,
			    D_ATTR_DIR_DATALENGTH, GV_VALID);
	}
	if (!isdir && r[G_FILE] != 0) {
		if (r[G_FILE] & D_ATTR_FILE_LINKCOUNT)
			GAB_VAL(ab, (uint32_t)va->va_nlink, G_FILE,
			    D_ATTR_FILE_LINKCOUNT, GV_VALID);
		if (r[G_FILE] & D_ATTR_FILE_TOTALSIZE)
			GAB_VAL(ab, (uint64_t)va->va_size + gi->rsrclen,
			    G_FILE, D_ATTR_FILE_TOTALSIZE, GV_VALID);
		if (r[G_FILE] & D_ATTR_FILE_ALLOCSIZE)
			GAB_VAL(ab, (uint64_t)va->va_bytes + gi->rsrcalloc,
			    G_FILE, D_ATTR_FILE_ALLOCSIZE, GV_VALID);
		if (r[G_FILE] & D_ATTR_FILE_IOBLOCKSIZE)
			GAB_VAL(ab, (uint32_t)va->va_blocksize, G_FILE,
			    D_ATTR_FILE_IOBLOCKSIZE, GV_VALID);
		if (r[G_FILE] & D_ATTR_FILE_CLUMPSIZE)	/* deprecated: 0 */
			GAB_VAL(ab, (uint32_t)0, G_FILE, D_ATTR_FILE_CLUMPSIZE,
			    GV_SOFT);
		if (r[G_FILE] & D_ATTR_FILE_DEVTYPE)
			GAB_VAL(ab, (int32_t)(gi->vtype == VCHR ||
			    gi->vtype == VBLK ? va->va_rdev : 0), G_FILE,
			    D_ATTR_FILE_DEVTYPE, GV_VALID);
		if (r[G_FILE] & D_ATTR_FILE_DATALENGTH)
			GAB_VAL(ab, (uint64_t)va->va_size, G_FILE,
			    D_ATTR_FILE_DATALENGTH, GV_VALID);
		if (r[G_FILE] & D_ATTR_FILE_DATAALLOCSIZE)
			GAB_VAL(ab, (uint64_t)va->va_bytes, G_FILE,
			    D_ATTR_FILE_DATAALLOCSIZE, GV_VALID);
		if (r[G_FILE] & D_ATTR_FILE_RSRCLENGTH)
			GAB_VAL(ab, gi->rsrclen, G_FILE,
			    D_ATTR_FILE_RSRCLENGTH, GV_VALID);
		if (r[G_FILE] & D_ATTR_FILE_RSRCALLOCSIZE)
			GAB_VAL(ab, gi->rsrcalloc, G_FILE,
			    D_ATTR_FILE_RSRCALLOCSIZE, GV_VALID);
	}
	if (use_fork && r[G_FORK] != 0) {
		if (r[G_FORK] & D_ATTR_CMNEXT_RELPATH)
			gab_str(ab, gi->relpath, G_FORK, D_ATTR_CMNEXT_RELPATH,
			    GV_VALID);
		if (r[G_FORK] & D_ATTR_CMNEXT_PRIVATESIZE)
			GAB_VAL(ab, zero, G_FORK, D_ATTR_CMNEXT_PRIVATESIZE,
			    GV_INVALID);
		if (r[G_FORK] & D_ATTR_CMNEXT_LINKID)
			GAB_VAL(ab, fid, G_FORK, D_ATTR_CMNEXT_LINKID,
			    GV_VALID);
		if (r[G_FORK] & D_ATTR_CMNEXT_NOFIRMLINKPATH)
			gab_str(ab, gi->path, G_FORK,
			    D_ATTR_CMNEXT_NOFIRMLINKPATH, GV_VALID);
		if (r[G_FORK] & D_ATTR_CMNEXT_REALDEVID)
			GAB_VAL(ab, (uint32_t)gi->fsid[0], G_FORK,
			    D_ATTR_CMNEXT_REALDEVID, GV_VALID);
		if (r[G_FORK] & D_ATTR_CMNEXT_REALFSID)
			gab_fixed(ab, fsid, sizeof(fsid), G_FORK,
			    D_ATTR_CMNEXT_REALFSID, GV_VALID);
		if (r[G_FORK] & D_ATTR_CMNEXT_CLONEID)
			GAB_VAL(ab, zero, G_FORK, D_ATTR_CMNEXT_CLONEID,
			    GV_INVALID);
		if (r[G_FORK] & D_ATTR_CMNEXT_EXT_FLAGS)
			GAB_VAL(ab, zero, G_FORK, D_ATTR_CMNEXT_EXT_FLAGS,
			    GV_INVALID);
		if (r[G_FORK] & D_ATTR_CMNEXT_RECURSIVE_GENCOUNT)
			GAB_VAL(ab, zero, G_FORK,
			    D_ATTR_CMNEXT_RECURSIVE_GENCOUNT, GV_INVALID);
		if (r[G_FORK] & D_ATTR_CMNEXT_ATTRIBUTION_TAG)
			GAB_VAL(ab, zero, G_FORK,
			    D_ATTR_CMNEXT_ATTRIBUTION_TAG, GV_INVALID);
		if (r[G_FORK] & D_ATTR_CMNEXT_CLONE_REFCNT)
			GAB_VAL(ab, (uint32_t)0, G_FORK,
			    D_ATTR_CMNEXT_CLONE_REFCNT, GV_INVALID);
	}
}

/*
 * A UUID for a FreeBSD mount (getattrlist's VOL_UUID): an Apple root
 * volume's is its AppleAPFSVolume's (darwin_apfs.c), any other mount's is
 * made from its fsid and type (RFC 9562 version 8).
 */
void
darwin_vol_uuid(const struct statfs *sf, uint8_t u[16])
{

	if (darwin_apfs_sys_uuid(curthread, sf, u))
		return;
	be32enc(u, sf->f_fsid.val[0]);
	be32enc(u + 4, sf->f_fsid.val[1]);
	memcpy(u + 8, "FBSD", 4);
	be32enc(u + 12, sf->f_type);
	u[6] = (u[6] & 0x0f) | 0x80;
	u[8] = (u[8] & 0x3f) | 0x80;
}

/* Volume attributes, with the common ones of its root, in xnu's order. */
static void
gi_pack_volume(struct gab *ab, struct ginfo *gi)
{
	const uint32_t *r = gi->req;
	const struct statfs *sf = gi->sf;
	struct vattr *va = &gi->va;
	struct d_gtimespec ts, zt = { 0, 0 };
	uint64_t bsize = sf->f_bsize, zero = 0;
	int32_t fsid[2] = { gi->fsid[0], gi->fsid[1] };
	uint32_t caps[8], vattrs[10];
	uint8_t u[16] = { 0 };

	if (r[G_CMN] & D_ATTR_CMN_ERROR)
		GAB_VAL(ab, (uint32_t)0, G_CMN, D_ATTR_CMN_ERROR, GV_VALID);
	if (r[G_CMN] & D_ATTR_CMN_NAME)
		gab_str(ab, gi->volname, G_CMN, D_ATTR_CMN_NAME, GV_VALID);
	if (r[G_CMN] & D_ATTR_CMN_DEVID)
		GAB_VAL(ab, fsid[0], G_CMN, D_ATTR_CMN_DEVID, GV_VALID);
	if (r[G_CMN] & D_ATTR_CMN_FSID)
		gab_fixed(ab, fsid, sizeof(fsid), G_CMN, D_ATTR_CMN_FSID,
		    GV_VALID);
	if (r[G_CMN] & D_ATTR_CMN_OBJTYPE)
		GAB_VAL(ab, (uint32_t)0, G_CMN, D_ATTR_CMN_OBJTYPE,
		    GV_INVALID);
	if (r[G_CMN] & D_ATTR_CMN_OBJTAG)
		GAB_VAL(ab, gi->tag, G_CMN, D_ATTR_CMN_OBJTAG, GV_VALID);
	if (r[G_CMN] & D_ATTR_CMN_OBJID)
		GAB_VAL(ab, zero, G_CMN, D_ATTR_CMN_OBJID, GV_INVALID);
	if (r[G_CMN] & D_ATTR_CMN_OBJPERMANENTID)
		GAB_VAL(ab, zero, G_CMN, D_ATTR_CMN_OBJPERMANENTID,
		    GV_INVALID);
	if (r[G_CMN] & D_ATTR_CMN_PAROBJID)
		GAB_VAL(ab, zero, G_CMN, D_ATTR_CMN_PAROBJID, GV_INVALID);
	if (r[G_CMN] & D_ATTR_CMN_SCRIPT)
		GAB_VAL(ab, (uint32_t)D_TEXTENCODING_MACUNICODE, G_CMN,
		    D_ATTR_CMN_SCRIPT, GV_INVALID);
	if (r[G_CMN] & D_ATTR_CMN_CRTIME) {
		if (va->va_birthtime.tv_sec != VNOVAL) {
			gi_time(&ts, &va->va_birthtime);
			GAB_VAL(ab, ts, G_CMN, D_ATTR_CMN_CRTIME, GV_VALID);
		} else
			GAB_VAL(ab, zt, G_CMN, D_ATTR_CMN_CRTIME, GV_INVALID);
	}
	gi_time(&ts, &va->va_mtime);
	if (r[G_CMN] & D_ATTR_CMN_MODTIME)
		GAB_VAL(ab, ts, G_CMN, D_ATTR_CMN_MODTIME, GV_VALID);
	if (r[G_CMN] & D_ATTR_CMN_CHGTIME)	/* xnu: the modification time */
		GAB_VAL(ab, ts, G_CMN, D_ATTR_CMN_CHGTIME, GV_INVALID);
	if (r[G_CMN] & D_ATTR_CMN_ACCTIME) {
		gi_time(&ts, &va->va_atime);
		GAB_VAL(ab, ts, G_CMN, D_ATTR_CMN_ACCTIME, GV_VALID);
	}
	if (r[G_CMN] & D_ATTR_CMN_BKUPTIME)
		GAB_VAL(ab, zt, G_CMN, D_ATTR_CMN_BKUPTIME, GV_INVALID);
	if (r[G_CMN] & D_ATTR_CMN_FNDRINFO)	/* HFS only, in xnu */
		gab_fixed(ab, gi->finfo, sizeof(gi->finfo), G_CMN,
		    D_ATTR_CMN_FNDRINFO, GV_INVALID);
	if (r[G_CMN] & D_ATTR_CMN_OWNERID)
		GAB_VAL(ab, (uint32_t)va->va_uid, G_CMN, D_ATTR_CMN_OWNERID,
		    GV_VALID);
	if (r[G_CMN] & D_ATTR_CMN_GRPID)
		GAB_VAL(ab, (uint32_t)va->va_gid, G_CMN, D_ATTR_CMN_GRPID,
		    GV_VALID);
	if (r[G_CMN] & D_ATTR_CMN_ACCESSMASK)
		GAB_VAL(ab, (uint32_t)(va->va_mode & ALLPERMS), G_CMN,
		    D_ATTR_CMN_ACCESSMASK, GV_VALID);
	if (r[G_CMN] & D_ATTR_CMN_FLAGS)
		GAB_VAL(ab, darwin_flags_out(va->va_flags), G_CMN,
		    D_ATTR_CMN_FLAGS, GV_VALID);
	if (r[G_CMN] & D_ATTR_CMN_USERACCESS)
		GAB_VAL(ab, gi->access, G_CMN, D_ATTR_CMN_USERACCESS,
		    GV_VALID);
	if (r[G_CMN] & D_ATTR_CMN_EXTENDED_SECURITY)
		gab_var(ab, NULL, 0, G_CMN, D_ATTR_CMN_EXTENDED_SECURITY,
		    GV_INVALID);
	if (r[G_CMN] & D_ATTR_CMN_UUID)
		gab_fixed(ab, u, sizeof(u), G_CMN, D_ATTR_CMN_UUID,
		    GV_INVALID);
	if (r[G_CMN] & D_ATTR_CMN_GRPUUID)
		gab_fixed(ab, u, sizeof(u), G_CMN, D_ATTR_CMN_GRPUUID,
		    GV_INVALID);
	if (r[G_CMN] & D_ATTR_CMN_FILEID)
		GAB_VAL(ab, zero, G_CMN, D_ATTR_CMN_FILEID, GV_INVALID);
	if (r[G_CMN] & D_ATTR_CMN_PARENTID)
		GAB_VAL(ab, zero, G_CMN, D_ATTR_CMN_PARENTID, GV_INVALID);

	if (r[G_VOL] & D_ATTR_VOL_FSTYPE)
		GAB_VAL(ab, (uint32_t)sf->f_type, G_VOL, D_ATTR_VOL_FSTYPE,
		    GV_VALID);
	if (r[G_VOL] & D_ATTR_VOL_SIGNATURE)
		GAB_VAL(ab, (uint32_t)0, G_VOL, D_ATTR_VOL_SIGNATURE,
		    GV_INVALID);
	if (r[G_VOL] & D_ATTR_VOL_SIZE)
		GAB_VAL(ab, bsize * sf->f_blocks, G_VOL, D_ATTR_VOL_SIZE,
		    GV_VALID);
	if (r[G_VOL] & D_ATTR_VOL_SPACEFREE)
		GAB_VAL(ab, bsize * sf->f_bfree, G_VOL, D_ATTR_VOL_SPACEFREE,
		    GV_VALID);
	if (r[G_VOL] & D_ATTR_VOL_SPACEAVAIL)
		GAB_VAL(ab, bsize * (sf->f_bavail < 0 ? 0 : sf->f_bavail),
		    G_VOL, D_ATTR_VOL_SPACEAVAIL, GV_VALID);
	if (r[G_VOL] & D_ATTR_VOL_SPACEUSED)
		GAB_VAL(ab, bsize * (sf->f_blocks - sf->f_bfree), G_VOL,
		    D_ATTR_VOL_SPACEUSED, GV_VALID);
	if (r[G_VOL] & D_ATTR_VOL_MINALLOCATION)
		GAB_VAL(ab, bsize, G_VOL, D_ATTR_VOL_MINALLOCATION, GV_VALID);
	if (r[G_VOL] & D_ATTR_VOL_ALLOCATIONCLUMP)
		GAB_VAL(ab, bsize, G_VOL, D_ATTR_VOL_ALLOCATIONCLUMP,
		    GV_VALID);
	if (r[G_VOL] & D_ATTR_VOL_IOBLOCKSIZE)
		GAB_VAL(ab, (uint32_t)sf->f_iosize, G_VOL,
		    D_ATTR_VOL_IOBLOCKSIZE, GV_VALID);
	if (r[G_VOL] & D_ATTR_VOL_OBJCOUNT)
		GAB_VAL(ab, (uint32_t)MIN(sf->f_files - MAX(sf->f_ffree, 0),
		    UINT32_MAX), G_VOL, D_ATTR_VOL_OBJCOUNT, GV_VALID);
	if (r[G_VOL] & D_ATTR_VOL_FILECOUNT)
		GAB_VAL(ab, (uint32_t)0, G_VOL, D_ATTR_VOL_FILECOUNT,
		    GV_INVALID);
	if (r[G_VOL] & D_ATTR_VOL_DIRCOUNT)
		GAB_VAL(ab, (uint32_t)0, G_VOL, D_ATTR_VOL_DIRCOUNT,
		    GV_INVALID);
	if (r[G_VOL] & D_ATTR_VOL_MAXOBJCOUNT)
		GAB_VAL(ab, (uint32_t)MIN(sf->f_files, UINT32_MAX), G_VOL,
		    D_ATTR_VOL_MAXOBJCOUNT, GV_VALID);
	if (r[G_VOL] & D_ATTR_VOL_MOUNTPOINT)
		gab_str(ab, darwin_path_view(sf->f_mntonname), G_VOL,
		    D_ATTR_VOL_MOUNTPOINT, GV_VALID);
	if (r[G_VOL] & D_ATTR_VOL_NAME)
		gab_str(ab, gi->volname, G_VOL, D_ATTR_VOL_NAME, GV_VALID);
	if (r[G_VOL] & D_ATTR_VOL_MOUNTFLAGS) {
		uint32_t mf = darwin_mntflags(sf->f_flags);

		/* as statfs gives them (darwin_statfs_conv) */
		if (darwin_apfs_sys_device(curthread, sf) != NULL)
			mf = darwin_mntflags_apple(mf,
			    darwin_path_view(sf->f_mntonname));
		GAB_VAL(ab, mf, G_VOL, D_ATTR_VOL_MOUNTFLAGS, GV_VALID);
	}
	if (r[G_VOL] & D_ATTR_VOL_MOUNTEDDEVICE) {
		/*
		 * As statfs gives it (darwin_statfs_conv): the Apple root's
		 * volumes are APFS devices ("/dev/disk3s5"), not datasets.
		 * CacheDelete takes a volume's APFS role from this device;
		 * with the dataset's name it had none, made no volume, and
		 * the wallpaper extensions died of the nil.
		 */
		const char *dev = darwin_apfs_sys_device(curthread, sf);

		gab_str(ab, dev != NULL ? dev : sf->f_mntfromname, G_VOL,
		    D_ATTR_VOL_MOUNTEDDEVICE, GV_VALID);
	}
	if (r[G_VOL] & D_ATTR_VOL_ENCODINGSUSED)	/* xnu: all, unreturned */
		GAB_VAL(ab, ~(uint64_t)0, G_VOL, D_ATTR_VOL_ENCODINGSUSED,
		    GV_INVALID);
	if (r[G_VOL] & D_ATTR_VOL_CAPABILITIES) {
		/* capabilities[4] (format, interfaces, 2 reserved), valid[4] */
		memset(caps, 0, sizeof(caps));
		caps[0] = D_VOL_CAP_FMT_PERSISTENTOBJECTIDS |
		    D_VOL_CAP_FMT_SPARSE_FILES | D_VOL_CAP_FMT_ZERO_RUNS |
		    D_VOL_CAP_FMT_CASE_PRESERVING | D_VOL_CAP_FMT_FAST_STATFS |
		    D_VOL_CAP_FMT_2TB_FILESIZE | D_VOL_CAP_FMT_PATH_FROM_ID |
		    D_VOL_CAP_FMT_64BIT_OBJECT_IDS;
		if (strcmp(sf->f_fstypename, "msdosfs") != 0 &&
		    strcmp(sf->f_fstypename, "cd9660") != 0)
			caps[0] |= D_VOL_CAP_FMT_SYMBOLICLINKS |
			    D_VOL_CAP_FMT_HARDLINKS |
			    D_VOL_CAP_FMT_HIDDEN_FILES;
		if (gi->case_sensitive)
			caps[0] |= D_VOL_CAP_FMT_CASE_SENSITIVE;
		if (sf->f_flags & (MNT_SUJ | MNT_GJOURNAL))
			caps[0] |= D_VOL_CAP_FMT_JOURNAL |
			    D_VOL_CAP_FMT_JOURNAL_ACTIVE;
		caps[1] = D_VOL_CAP_INT_ATTRLIST | D_VOL_CAP_INT_ADVLOCK |
		    D_VOL_CAP_INT_FLOCK | D_VOL_CAP_INT_USERACCESS |
		    D_VOL_CAP_INT_EXTENDED_ATTR | D_VOL_CAP_INT_BARRIERFSYNC;
		caps[4] = D_VOL_CAP_FMT_ALL;
		caps[5] = D_VOL_CAP_INT_ALL;
		gab_fixed(ab, caps, sizeof(caps), G_VOL,
		    D_ATTR_VOL_CAPABILITIES, GV_VALID);
	}
	if (r[G_VOL] & D_ATTR_VOL_UUID) {
		darwin_vol_uuid(sf, u);
		gab_fixed(ab, u, sizeof(u), G_VOL, D_ATTR_VOL_UUID, GV_VALID);
		memset(u, 0, sizeof(u));
	}
	if (r[G_VOL] & D_ATTR_VOL_MOUNTEXTFLAGS)
		GAB_VAL(ab, (uint32_t)0, G_VOL, D_ATTR_VOL_MOUNTEXTFLAGS,
		    GV_VALID);
	if (r[G_VOL] & D_ATTR_VOL_QUOTA_SIZE)
		GAB_VAL(ab, zero, G_VOL, D_ATTR_VOL_QUOTA_SIZE, GV_INVALID);
	if (r[G_VOL] & D_ATTR_VOL_RESERVED_SIZE)
		GAB_VAL(ab, zero, G_VOL, D_ATTR_VOL_RESERVED_SIZE, GV_INVALID);
	if (r[G_VOL] & D_ATTR_VOL_ATTRIBUTES) {
		/* validattr, then nativeattr: the same here */
		vattrs[0] = vattrs[5] = D_GA_CMN_VALID;
		vattrs[1] = vattrs[6] = D_GA_VOL_VALID;
		vattrs[2] = vattrs[7] = D_GA_DIR_VALID;
		vattrs[3] = vattrs[8] = D_GA_FILE_VALID;
		vattrs[4] = vattrs[9] = 0;
		gab_fixed(ab, vattrs, sizeof(vattrs), G_VOL,
		    D_ATTR_VOL_ATTRIBUTES, GV_VALID);
	}
	if (r[G_VOL] & D_ATTR_VOL_FSTYPENAME)
		/* as statfs gives it (darwin_statfs_conv) */
		gab_str(ab, darwin_mount_is_disk(sf) ||
		    darwin_apfs_sys_device(curthread, sf) != NULL ? "apfs" :
		    sf->f_fstypename, G_VOL, D_ATTR_VOL_FSTYPENAME, GV_VALID);
	if (r[G_VOL] & D_ATTR_VOL_FSSUBTYPE)
		GAB_VAL(ab, (uint32_t)0, G_VOL, D_ATTR_VOL_FSSUBTYPE,
		    GV_VALID);
	if (r[G_VOL] & D_ATTR_VOL_OWNER)
		GAB_VAL(ab, (uint32_t)sf->f_owner, G_VOL, D_ATTR_VOL_OWNER,
		    GV_VALID);
	if (r[G_VOL] & D_ATTR_VOL_INFO)
		ab->actual[G_VOL] |= D_ATTR_VOL_INFO;
}

/* xnu's checks on the attribute list and options (getattrlist_internal). */
static int
gi_validate(const struct d_galist *al, uint64_t options,
    __enum_uint8(vtype) vtype)
{
	const uint32_t *a = al->attrs;
	bool use_fork = (options & D_FSOPT_ATTR_CMN_EXTENDED) != 0;
	bool return_valid = (a[G_CMN] & D_ATTR_CMN_RETURNED_ATTRS) != 0;

	if (al->bitmapcount != D_ATTR_BIT_MAP_COUNT)
		return (EINVAL);
	if ((options & D_FSOPT_PACK_INVAL_ATTRS) &&
	    (!return_valid || (a[G_FORK] && !use_fork)))
		return (EINVAL);
	if (a[G_VOL] != 0) {
		if (a[G_FILE] || a[G_DIR] || (a[G_FORK] && !use_fork))
			return (EINVAL);
		if ((a[G_CMN] & D_ATTR_CMN_VOL_INVALID) && !return_valid)
			return (EINVAL);
		if ((a[G_CMN] & ~D_ATTR_CMN_VOL_TAB) ||
		    (a[G_VOL] & ~D_ATTR_VOL_TAB))
			return (EINVAL);
		return (0);
	}
	if ((a[G_CMN] & (D_ATTR_CMN_GEN_COUNT | D_ATTR_CMN_DOCUMENT_ID)) &&
	    !use_fork)
		return (EINVAL);
	if (!use_fork && (a[G_FORK] & D_ATTR_CMNEXT_VALIDMASK))
		return (EINVAL);
	if (use_fork && (a[G_FORK] & D_ATTR_FORK_VALIDMASK))
		return (EINVAL);
	/* every common bit is in xnu's table; the others by object type */
	if (vtype == VDIR && (a[G_DIR] & ~D_ATTR_DIR_TAB))
		return (EINVAL);
	if (vtype != VDIR && (a[G_FILE] & ~D_ATTR_FILE_TAB))
		return (EINVAL);
	if (use_fork && (a[G_FORK] & ~D_ATTR_CMNEXT_VALIDMASK))
		return (EINVAL);
	return (0);
}

/* A request for the (validated) attribute list al. */
static struct ginfo *
gi_alloc(const struct d_galist *al, uint64_t options)
{
	struct ginfo *gi;
	int i;

	gi = malloc(sizeof(*gi), M_DARWIN_GA, M_WAITOK | M_ZERO);
	for (i = 0; i < G_COUNT; i++)
		gi->req[i] = al->attrs[i];
	if ((options & D_FSOPT_ATTR_CMN_EXTENDED) == 0)
		gi->req[G_FORK] = 0;
	gi->volume = gi->req[G_VOL] != 0;
	return (gi);
}

static void
gi_free(struct ginfo *gi)
{

	if (gi->pathfree != NULL)
		free(gi->pathfree, M_TEMP);
	if (gi->relfree != NULL)
		free(gi->relfree, M_TEMP);
	free(gi->sf, M_DARWIN_GA);
	free(gi, M_DARWIN_GA);
}

/*
 * Gather and pack vp's attributes (vp referenced and unlocked, and kept):
 * the whole result -- its length, the returned set, the values -- in a new
 * buffer, *bufp, of *totalp bytes.
 */
static int
gi_build(struct thread *td, struct vnode *vp, struct ginfo *gi,
    uint64_t options, char **bufp, size_t *totalp)
{
	struct gab ab;
	struct vnode *rvp = NULL;
	size_t total = 0, hdr;
	bool use_fork = (options & D_FSOPT_ATTR_CMN_EXTENDED) != 0;
	bool return_valid;
	int i, error;

	*bufp = NULL;
	ab.base = NULL;
	return_valid = (gi->req[G_CMN] & D_ATTR_CMN_RETURNED_ATTRS) != 0;
	gi->mp = vp->v_mount;
	if (gi->mp == NULL) {
		error = EBADF;
		goto out;
	}
	/* a firmlink's file is on its volume (darwin_file.c's darwin_firmlink) */
	gi->mp = darwin_firmlink_volume(td, gi->mp);
	gi->fsid[0] = DARWIN_DEV(gi->mp->mnt_stat.f_fsid.val[0]);
	gi->fsid[1] = gi->mp->mnt_stat.f_fsid.val[1];
	/* no vnode is locked yet: the ids below are swapped under locks */
	darwin_fileid_prime(gi->mp);
	gi->tag = gi_tag(gi->mp->mnt_stat.f_fstypename);

	if (gi->volume) {
		/* the volume's root stands for it; statfs for its numbers */
		gi->sf = malloc(sizeof(*gi->sf), M_DARWIN_GA, M_WAITOK);
		if ((error = vfs_busy(gi->mp, 0)) != 0)
			goto out;
		error = VFS_ROOT(gi->mp, LK_SHARED, &rvp);
		if (error == 0) {
			error = VFS_STATFS(gi->mp, gi->sf);
			/*
			 * As kern_statfs: a jailed caller (the Apple root)
			 * sees mount points below its root, not the host's
			 * (cfprefsd made its temporary files in
			 * /compat/apple/private/.TemporaryItems, which isn't
			 * there inside the jail, and saved no preferences).
			 */
			if (error == 0)
				prison_enforce_statfs(td->td_ucred, gi->mp,
				    gi->sf);
			if (error != 0) {
				vput(rvp);
				rvp = NULL;
			}
		}
		vfs_unbusy(gi->mp);
		if (error != 0)
			goto out;
		gi_volname(td, gi->sf, gi->volname, sizeof(gi->volname));
		error = gi_locked(gi, rvp, td);
		VOP_UNLOCK(rvp);
		if (error != 0)
			goto out;
	} else {
		vn_lock(vp, LK_SHARED | LK_RETRY);
		error = gi_locked(gi, vp, td);
		VOP_UNLOCK(vp);
		if (error != 0)
			goto out;
		/* what the object type doesn't have isn't asked for */
		if (gi->vtype == VDIR)
			gi->req[G_FILE] = 0;
		else
			gi->req[G_DIR] = 0;
		if ((error = gi_unlocked(gi, vp, td)) != 0)
			goto out;
	}

	/* measure, allocate, pack */
	hdr = sizeof(uint32_t) + (return_valid ? sizeof(ab.actual) : 0);
	for (i = 0; i < 2; i++) {
		memset(ab.actual, 0, sizeof(ab.actual));
		ab.omit = return_valid &&
		    (options & D_FSOPT_PACK_INVAL_ATTRS) == 0;
		ab.fixed = hdr;
		ab.var = 0;
		if (gi->volume)
			gi_pack_volume(&ab, gi);
		else
			gi_pack(&ab, gi, use_fork);
		if (i == 1)
			break;
		total = ab.fixed + ab.var;
		if (total > D_ATTR_MAX_BUFFER) {
			error = ENOMEM;
			goto out;
		}
		ab.fixedsize = ab.fixed;
		ab.base = malloc(total, M_DARWIN_GA, M_WAITOK | M_ZERO);
	}
	KASSERT(ab.fixed == ab.fixedsize && ab.fixed + ab.var == total,
	    ("darwin getattrlist: packed %zu+%zu, measured %zu", ab.fixed,
	    ab.var, total));
	*(uint32_t *)ab.base = (uint32_t)total;
	if (return_valid) {
		ab.actual[G_CMN] |= D_ATTR_CMN_RETURNED_ATTRS;
		memcpy(ab.base + sizeof(uint32_t), ab.actual,
		    sizeof(ab.actual));
	}
	*bufp = ab.base;
	*totalp = total;
	ab.base = NULL;
out:
	if (rvp != NULL)
		vrele(rvp);
	free(ab.base, M_DARWIN_GA);
	return (error);
}

/*
 * getattrlist on a referenced, unlocked vnode, which is released here: the
 * attribute list and the result buffer are the caller's.
 */
static int
darwin_getattrlist_vp(struct thread *td, struct vnode *vp,
    const void *ualist, void *ubuf, size_t bufsize, uint64_t options)
{
	struct d_galist al;
	struct ginfo *gi;
	char *buf;
	size_t total;
	int error;

	if (bufsize < sizeof(uint32_t)) {
		error = ERANGE;
		goto out;
	}
	if ((error = copyin(ualist, &al, sizeof(al))) != 0)
		goto out;
	if ((error = gi_validate(&al, options, vp->v_type)) != 0)
		goto out;
	gi = gi_alloc(&al, options);
	error = gi_build(td, vp, gi, options, &buf, &total);
	gi_free(gi);
	if (error == 0) {
		error = copyout(buf, ubuf, MIN(bufsize, total));
		free(buf, M_DARWIN_GA);
	}
out:
	vrele(vp);
	return (error);
}

static int
darwin_getattrlist_path(struct thread *td, int dirfd, const char *upath,
    const void *ualist, void *ubuf, size_t bufsize, uint64_t options)
{
	struct nameidata nd;
	uint64_t flags;
	int error;

	flags = (options & (D_FSOPT_NOFOLLOW | D_FSOPT_NOFOLLOW_ANY)) ?
	    NOFOLLOW : FOLLOW;
	if (options & D_FSOPT_RESOLVE_BENEATH)
		flags |= RBENEATH;
	NDINIT_AT(&nd, LOOKUP, flags | AUDITVNODE1, UIO_USERSPACE, upath,
	    dirfd);
	if ((error = namei(&nd)) != 0)
		return (error);
	NDFREE_PNBUF(&nd);
	return (darwin_getattrlist_vp(td, nd.ni_vp, ualist, ubuf, bufsize,
	    options));
}

/* getattrlist(path, alist, buf, size, options) */
int
darwin_getattrlist(struct thread *td, void *argp)
{
	register_t *a = argp;

	return (darwin_getattrlist_path(td, AT_FDCWD, (const char *)a[0],
	    (const void *)a[1], (void *)a[2], (size_t)a[3], (uint64_t)a[4]));
}

/* getattrlistat(fd, path, alist, buf, size, options) */
int
darwin_getattrlistat(struct thread *td, void *argp)
{
	register_t *a = argp;

	return (darwin_getattrlist_path(td, darwin_atfd((int)a[0]),
	    (const char *)a[1], (const void *)a[2], (void *)a[3],
	    (size_t)a[4], (uint64_t)a[5]));
}

/* fgetattrlist(fd, alist, buf, size, options) */
int
darwin_fgetattrlist(struct thread *td, void *argp)
{
	register_t *a = argp;
	struct file *fp;
	struct vnode *vp;
	int error;

	error = getvnode(td, (int)a[0], &cap_fstat_rights, &fp);
	if (error != 0)
		return (error);
	vp = fp->f_vnode;
	vref(vp);
	fdrop(fp, td);
	return (darwin_getattrlist_vp(td, vp, (const void *)a[1],
	    (void *)a[2], (size_t)a[3], (uint64_t)a[4]));
}

/* ---- getattrlistbulk ---- */

/*
 * xnu's get_error_attributes: an entry whose attributes couldn't be had
 * still gives its name, and its error if ATTR_CMN_ERROR was asked for.
 * (Under FSOPT_PACK_INVAL_ATTRS xnu also leaves zeroed room for the other
 * attributes asked for; not here.)  A new buffer, as gi_build's.
 */
static void
gb_error_entry(const char *name, bool want_error, int error, char **bufp,
    size_t *totalp)
{
	struct d_gattrref ar;
	uint32_t actual[G_COUNT] = { D_ATTR_CMN_RETURNED_ATTRS |
	    D_ATTR_CMN_NAME };
	size_t fixed, namelen = strlen(name) + 1, total;
	uint32_t e;
	char *b;

	fixed = sizeof(uint32_t) + sizeof(actual) + sizeof(ar) +
	    (want_error ? sizeof(e) : 0);
	total = fixed + roundup2(namelen, 4);
	b = malloc(total, M_DARWIN_GA, M_WAITOK | M_ZERO);
	*(uint32_t *)b = (uint32_t)total;
	fixed = sizeof(uint32_t) + sizeof(actual);
	if (want_error) {
		actual[G_CMN] |= D_ATTR_CMN_ERROR;
		e = (uint32_t)darwin_errno(error);
		memcpy(b + fixed, &e, sizeof(e));
		fixed += sizeof(e);
	}
	ar.attr_dataoffset = (int32_t)sizeof(ar);	/* right after it */
	ar.attr_length = (uint32_t)namelen;
	memcpy(b + fixed, &ar, sizeof(ar));
	memcpy(b + fixed + sizeof(ar), name, namelen);
	memcpy(b + sizeof(uint32_t), actual, sizeof(actual));
	*bufp = b;
	*totalp = total;
}

/*
 * One entry of a directory being listed: dvp's child name, looked up as
 * xnu's readdirattr does (not following a symlink, not crossing into a
 * file system mounted on it), its attributes packed with the entry's name
 * and dvp as its parent.  An entry that can't be looked up is skipped
 * (*bufp NULL); one whose attributes can't be had is an error entry.
 */
static void
gb_entry(struct thread *td, struct vnode *dvp, uint64_t dvp_id,
    const char *name, const struct d_galist *al, uint64_t options,
    char **bufp, size_t *totalp)
{
	struct nameidata nd;
	struct ginfo *gi;
	struct vnode *vp;
	int error;

	*bufp = NULL;
	/*
	 * namei() consumes a reference on a starting directory given as a
	 * vnode; dvp's is the open file's, so namei gets one of its own.
	 * Without it each entry looked up dropped one of the directory's
	 * references: its use count went below zero (saturated), and on
	 * nullfs (the Apple root's firmlinks) the vnode was freed in use.
	 */
	vrefact(dvp);
	NDINIT_ATVP(&nd, LOOKUP, NOFOLLOW | NOCROSSMOUNT, UIO_SYSSPACE, name,
	    dvp);
	if (namei(&nd) != 0)
		return;
	NDFREE_PNBUF(&nd);
	vp = nd.ni_vp;
	gi = gi_alloc(al, options);
	gi->name = name;
	gi->parentid = dvp_id;
	gi->parent_ok = true;
	/* what the object type doesn't have isn't asked for (gi_build) */
	error = gi_build(td, vp, gi, options, bufp, totalp);
	gi_free(gi);
	vrele(vp);
	if (error != 0)
		gb_error_entry(name, (al->attrs[G_CMN] & D_ATTR_CMN_ERROR) != 0,
		    error, bufp, totalp);
}

/* xnu's: the length, the returned set and the name's reference */
#define	D_GB_MIN_BUF	(sizeof(uint32_t) + G_COUNT * sizeof(uint32_t) + \
	sizeof(struct d_gattrref))
#define	D_GB_READ_SIZE	8192
/* what LIST_DIRECTORY alone allows (xnu's LIST_DIR_ATTRS); the rest: SEARCH */
#define	D_GB_LIST_ATTRS	(D_ATTR_CMN_NAME | D_ATTR_CMN_OBJTYPE | \
	D_ATTR_CMN_FILEID | D_ATTR_CMN_RETURNED_ATTRS | D_ATTR_CMN_ERROR)

/*
 * getattrlistbulk(dirfd, alist, buf, size, options) (461), as xnu's
 * getattrlistbulk with its readdirattr fallback: the directory's entries
 * from the descriptor's offset, without . and .., each one's getattrlist
 * result (FSOPT_ATTR_CMN_EXTENDED always) padded to 8 bytes, as many as
 * fit; the count, 0 at the end, ERANGE if not even one fits.
 *
 * xnu keeps the place in a per-descriptor cache of entries; here it is the
 * descriptor's offset (lseek to 0 starts over, as there): after a buffer
 * fills, the offset of the next entry (d_off, which ZFS, UFS, tmpfs, devfs
 * and the others give).  A file system that gives none resumes after the
 * entries VOP_READDIR returned with it, skipping what didn't fit.  Not
 * done: FSOPT_LIST_SNAPSHOT (ENOTSUP).
 */
int
darwin_getattrlistbulk(struct thread *td, void *argp)
{
	register_t *a = argp;
	char *ubuf = (char *)a[2];
	size_t bufsize = (size_t)a[3], used = 0, total, entlen, left;
	uint64_t options = (uint64_t)a[4] | D_FSOPT_ATTR_CMN_EXTENDED;
	static const char zero[8];
	struct d_galist al;
	struct file *fp;
	struct vnode *dvp;
	struct vattr dva;
	struct dirent *dp;
	struct iovec iov;
	struct uio uio;
	off_t off, resume, next;
	char *dbuf = NULL, *ent;
	int count = 0, eof = 0, len = 0, pos = 0, acc, error;

	if ((error = copyin((void *)a[1], &al, sizeof(al))) != 0)
		return (error);
	if (al.bitmapcount != D_ATTR_BIT_MAP_COUNT || al.attrs[G_VOL] != 0 ||
	    (al.attrs[G_CMN] & D_ATTR_BULK_REQUIRED) != D_ATTR_BULK_REQUIRED)
		return (EINVAL);
	/* entries of either type: both tables */
	if ((error = gi_validate(&al, options, VDIR)) != 0 ||
	    (error = gi_validate(&al, options, VREG)) != 0)
		return (error);
	error = getvnode(td, (int)a[0], &cap_read_rights, &fp);
	if (error != 0)
		return (error);
	if ((fp->f_flag & FREAD) == 0) {
		fdrop(fp, td);
		return (EBADF);
	}
	dvp = fp->f_vnode;
	off = foffset_lock(fp, 0);
	resume = off;

	vn_lock(dvp, LK_SHARED | LK_RETRY);
	if (dvp->v_type != VDIR)
		error = dvp->v_type == VBAD ? EBADF : ENOTDIR;
	else if (options & D_FSOPT_LIST_SNAPSHOT)
		error = ENOTSUP;
	else {
		acc = VREAD;
		if ((al.attrs[G_CMN] & ~D_GB_LIST_ATTRS) ||
		    al.attrs[G_FILE] || al.attrs[G_DIR])
			acc |= VEXEC;
		error = VOP_ACCESS(dvp, acc, td->td_ucred, td);
		if (error == 0)
			error = VOP_GETATTR(dvp, &dva, td->td_ucred);
	}
	VOP_UNLOCK(dvp);
	if (error != 0)
		goto out;
	if (dvp->v_mount != NULL)
		dva.va_fileid = darwin_fileid(dvp->v_mount, dva.va_fileid);

	dbuf = malloc(D_GB_READ_SIZE, M_DARWIN_GA, M_WAITOK);
	while (bufsize - used > D_GB_MIN_BUF) {
		if (pos >= len) {
			/* the next run of entries, from where the last ended */
			if (eof)
				break;
			iov.iov_base = dbuf;
			iov.iov_len = D_GB_READ_SIZE;
			uio.uio_iov = &iov;
			uio.uio_iovcnt = 1;
			uio.uio_offset = off;
			uio.uio_resid = D_GB_READ_SIZE;
			uio.uio_segflg = UIO_SYSSPACE;
			uio.uio_rw = UIO_READ;
			uio.uio_td = td;
			vn_lock(dvp, LK_SHARED | LK_RETRY);
			if (VN_IS_DOOMED(dvp))
				error = EBADF;
			else
				error = VOP_READDIR(dvp, &uio, fp->f_cred, &eof,
				    NULL, NULL);
			VOP_UNLOCK(dvp);
			if (error != 0)
				break;
			len = D_GB_READ_SIZE - uio.uio_resid;
			pos = 0;
			off = uio.uio_offset;
			if (len == 0) {
				eof = 1;
				resume = off;
				break;
			}
		}
		dp = (struct dirent *)(dbuf + pos);
		if (dp->d_reclen == 0 || pos + dp->d_reclen > len) {
			pos = len;		/* malformed: the run's end */
			resume = off;
			continue;
		}
		/* where the entry after this one starts */
		next = pos + dp->d_reclen == len || dp->d_off == 0 ? off :
		    dp->d_off;
		if (dp->d_fileno == 0 || dp->d_type == DT_WHT ||
		    dp->d_namlen == 0 || (dp->d_name[0] == '.' &&
		    (dp->d_namlen == 1 || (dp->d_namlen == 2 &&
		    dp->d_name[1] == '.')))) {
			pos += dp->d_reclen;
			resume = next;
			continue;
		}
		gb_entry(td, dvp, dva.va_fileid, dp->d_name, &al, options,
		    &ent, &total);
		if (ent == NULL) {		/* gone meanwhile: skipped */
			pos += dp->d_reclen;
			resume = next;
			continue;
		}
		left = bufsize - used;
		if (total > left) {
			free(ent, M_DARWIN_GA);
			break;			/* for the next call */
		}
		/* padded to 8, if that fits; if not, the last entry */
		entlen = roundup2(total, 8);
		if (entlen > left)
			entlen = total;
		*(uint32_t *)ent = (uint32_t)entlen;
		error = copyout(ent, ubuf + used, total);
		if (error == 0 && entlen > total)
			error = copyout(zero, ubuf + used + total,
			    entlen - total);
		free(ent, M_DARWIN_GA);
		if (error != 0)
			break;
		used += entlen;
		count++;
		pos += dp->d_reclen;
		resume = next;
		if (entlen == total && total % 8 != 0)
			break;
	}
	/* xnu: entries returned make the call a success */
	if (count > 0)
		error = 0;
	else if (error == 0 && !(eof && pos >= len))
		error = ERANGE;		/* not at the end: none fit */
out:
	foffset_unlock(fp, resume, 0);
	fdrop(fp, td);
	free(dbuf, M_DARWIN_GA);
	if (error == 0)
		td->td_retval[0] = count;
	return (error);
}
