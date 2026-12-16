/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Darwin's mount(2) and unmount(2) (syscalls 167 and 159), for the Apple
 * root: a volume on a disk darwin.ko made (darwin_diskimage.c, its APFS
 * volumes darwin_apfs.c's) is mounted as a tmpfs; a volume of the system's
 * containers is its ZFS dataset, mounted already (darwin_mount_sys).
 * Nothing else mounts.
 *
 * Who needs it first: Setup Assistant's RAM disk.  StorageKit erases it to
 * APFS and mounts the volume ("setup", diskMs1) through DiskArbitration,
 * which runs mount_apfs: mount("apfs", dir, flags, &args), args' first
 * field the device's path; then mbsystemadministration unmounts it and
 * mounts it again at /var/setup (the setup user's home).  There is no
 * APFS here, and the disk holds no volume (the volume is the registry's
 * only), so what is mounted is an empty tmpfs of the disk's size, "from"
 * the device: DiskArbitration finds the mount by that name (getfsstat's
 * f_mntfromname), and statfs calls it apfs (darwin_file.c).  The files
 * are gone at the unmount, as a RAM disk's are when it detaches (MY
 * CHOICE: the user chose tmpfs for this disk, 2026-12-16).
 *
 * The jail may not mount (no allow.mount): the mount and unmount are
 * darwin.ko's, made with a root credential of the host's (prison0) for
 * the one call, and only for a root caller and these devices.  Another
 * file system's mount is ENOTSUP; an update (MNT_UPDATE) of a mount here
 * succeeds and changes nothing.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/fcntl.h>
#include <sys/jail.h>
#include <sys/malloc.h>
#include <sys/mount.h>
#include <sys/namei.h>
#include <sys/proc.h>
#include <sys/syscallsubr.h>
#include <sys/ucred.h>
#include <sys/vnode.h>

#include <compat/darwin/darwin.h>

/* Darwin's mount flags (SDK sys/mount.h) that carry over */
#define	D_MNT_RDONLY	0x00000001
#define	D_MNT_NOEXEC	0x00000004
#define	D_MNT_NOSUID	0x00000008
#define	D_MNT_UPDATE	0x00010000
#define	D_MNT_FORCE	0x00080000

/* The device a mount is of, if it is one of darwin.ko's disks: its size. */
static bool
darwin_mount_disk(const char *from, uint64_t *sizep)
{

	if (strncmp(from, "/dev/", 5) != 0)
		return (false);
	return (darwin_diskimage_node(from + 5, sizep));
}

/* Whether sf is of a mount darwin_mount made. */
bool
darwin_mount_is_disk(const struct statfs *sf)
{
	uint64_t size;

	return (strcmp(sf->f_fstypename, "tmpfs") == 0 &&
	    darwin_mount_disk(sf->f_mntfromname, &size));
}

/*
 * td's credential, for the call, swapped for root's in the host (prison0);
 * returns the caller's, to put back with darwin_mount_cred_restore.
 */
static struct ucred *
darwin_mount_cred_host(struct thread *td)
{
	struct ucred *saved = td->td_ucred, *cr;

	cr = crdup(saved);
	prison_free(cr->cr_prison);
	cr->cr_prison = &prison0;
	prison_hold(&prison0);
	td->td_ucred = cr;
	return (saved);
}

static void
darwin_mount_cred_restore(struct thread *td, struct ucred *saved)
{
	struct ucred *cr = td->td_ucred;

	td->td_ucred = saved;
	crfree(cr);
}

/*
 * A volume of the system's containers (darwin_apfs.c: the Apple root's own
 * file systems), mounted where launchd's boot tasks put it (apfs_boot_util:
 * VM, Preboot, xART, Data, ... under /System/Volumes).  Each is a ZFS
 * dataset of the host's that the host has mounted there already
 * (darwin/apple/mkroot.sh), so the mount succeeds when dir is a mount's
 * root and changes nothing.  A volume with no dataset there cannot be
 * mounted (ENXIO).
 */
static int
darwin_mount_sys(struct thread *td, const char *from, const char *dir,
    int dflags)
{
	struct nameidata nd;
	bool covered;
	int error;

	NDINIT(&nd, LOOKUP, FOLLOW | LOCKLEAF, UIO_SYSSPACE, dir);
	if ((error = namei(&nd)) == 0) {
		NDFREE_PNBUF(&nd);
		covered = (nd.ni_vp->v_vflag & VV_ROOT) != 0;
		vput(nd.ni_vp);
		if (!covered)
			error = ENXIO;
	}
	darwin_log("darwin: pid %d (%s): mount of %s (apfs) on %s, flags "
	    "0x%x: %s\n", td->td_proc->p_pid, td->td_proc->p_comm, from, dir,
	    dflags, error == 0 ? "its dataset" : error == ENXIO ?
	    "no dataset there" : "no directory there");
	return (error);
}

/*
 * An update of the mount at dir (MNT_UPDATE): succeeds, changing nothing,
 * when dir is the root of a mount the jail sees (the Apple root's /, a
 * volume's dataset, a tmpfs disk's: the jail's root is zroot/apple's);
 * EINVAL otherwise, as xnu's for a path that is not a mount point.
 */
static int
darwin_mount_update(struct thread *td, const char *dir, int dflags)
{
	struct nameidata nd;
	bool covered;
	int error;

	NDINIT(&nd, LOOKUP, FOLLOW | LOCKLEAF, UIO_SYSSPACE, dir);
	if ((error = namei(&nd)) != 0)
		return (error);
	NDFREE_PNBUF(&nd);
	covered = (nd.ni_vp->v_vflag & VV_ROOT) != 0;
	vput(nd.ni_vp);
	darwin_log("darwin: pid %d (%s): update of the mount on %s, flags "
	    "0x%x: %s\n", td->td_proc->p_pid, td->td_proc->p_comm, dir, dflags,
	    covered ? "nothing to change" : "not a mount");
	return (covered ? 0 : EINVAL);
}

/* mount(type, dir, flags, data) */
int
darwin_mount(struct thread *td, void *argp)
{
	register_t *a = argp;
	struct nameidata nd;
	struct mount *mp;
	struct mntarg *ma;
	struct ucred *saved;
	char type[MFSNAMELEN], *dir, *from;
	uint64_t size, fspec;
	int dflags, flags, error;

	dflags = (int)a[2];
	error = copyinstr((const void *)a[0], type, sizeof(type), NULL);
	if (error != 0)
		return (error);
	if (strcmp(type, "apfs") != 0) {
		darwin_log("darwin: pid %d (%s): mount of type %s: not here\n",
		    td->td_proc->p_pid, td->td_proc->p_comm, type);
		return (EOPNOTSUPP);
	}
	if (td->td_ucred->cr_uid != 0)
		return (EPERM);
	dir = malloc(MAXPATHLEN, M_TEMP, M_WAITOK);
	from = malloc(MAXPATHLEN, M_TEMP, M_WAITOK);
	if ((error = copyinstr((const void *)a[1], dir, MAXPATHLEN, NULL)) != 0)
		goto out;
	/*
	 * An update (mount_apfs -u, launchd's mount-phase-2 upgrading /):
	 * its args name no device; it changes nothing of a mount here
	 */
	if ((dflags & D_MNT_UPDATE) != 0) {
		error = darwin_mount_update(td, dir, dflags);
		goto out;
	}
	/* struct apfs_mount_args: the device's path first */
	error = copyin((const void *)a[3], &fspec, sizeof(fspec));
	if (error == 0)
		error = copyinstr((const void *)(uintptr_t)fspec, from,
		    MAXPATHLEN, NULL);
	if (error != 0)
		goto out;
	if (darwin_apfs_sys_volume(from)) {
		error = darwin_mount_sys(td, from, dir, dflags);
		goto out;
	}
	if (!darwin_mount_disk(from, &size)) {
		darwin_log("darwin: pid %d (%s): mount of %s (apfs) on %s: "
		    "not a disk here\n", td->td_proc->p_pid,
		    td->td_proc->p_comm, from, dir);
		error = EOPNOTSUPP;
		goto out;
	}
	darwin_log("darwin: pid %d (%s): mount of %s (apfs) on %s, flags "
	    "0x%x: a tmpfs\n", td->td_proc->p_pid, td->td_proc->p_comm, from,
	    dir, dflags);
	flags = 0;
	if ((dflags & D_MNT_RDONLY) != 0)
		flags |= MNT_RDONLY;
	if ((dflags & D_MNT_NOEXEC) != 0)
		flags |= MNT_NOEXEC;
	if ((dflags & D_MNT_NOSUID) != 0)
		flags |= MNT_NOSUID;
	ma = mount_arg(NULL, "fstype", "tmpfs", -1);
	ma = mount_arg(ma, "fspath", dir, -1);
	ma = mount_arg(ma, "from", from, -1);
	ma = mount_argf(ma, "size", "%ju", (uintmax_t)size);
	saved = darwin_mount_cred_host(td);
	error = kernel_mount(ma, flags);
	darwin_mount_cred_restore(td, saved);
	if (error != 0) {
		darwin_log("darwin: mount of %s on %s: error %d\n", from, dir,
		    error);
		goto out;
	}
	/* tmpfs names itself "tmpfs" whatever "from" says: the device */
	NDINIT(&nd, LOOKUP, FOLLOW | LOCKLEAF, UIO_SYSSPACE, dir);
	if (namei(&nd) == 0) {
		NDFREE_PNBUF(&nd);
		mp = nd.ni_vp->v_mount;
		if ((nd.ni_vp->v_vflag & VV_ROOT) != 0 &&
		    strcmp(mp->mnt_stat.f_fstypename, "tmpfs") == 0)
			vfs_mountedfrom(mp, from);
		vput(nd.ni_vp);
	}
out:
	free(from, M_TEMP);
	free(dir, M_TEMP);
	return (error);
}

/* unmount(dir, flags): of a mount darwin_mount made, and nothing else */
int
darwin_unmount(struct thread *td, void *argp)
{
	register_t *a = argp;
	struct nameidata nd;
	struct ucred *saved;
	struct mount *mp;
	bool ours;
	int error;

	if (td->td_ucred->cr_uid != 0)
		return (EPERM);
	NDINIT(&nd, LOOKUP, FOLLOW | LOCKLEAF, UIO_USERSPACE,
	    (const char *)a[0]);
	if ((error = namei(&nd)) != 0)
		return (error);
	NDFREE_PNBUF(&nd);
	mp = nd.ni_vp->v_mount;
	ours = (nd.ni_vp->v_vflag & VV_ROOT) != 0 && mp != NULL &&
	    darwin_mount_is_disk(&mp->mnt_stat);
	vput(nd.ni_vp);
	if (!ours) {
		darwin_log("darwin: pid %d (%s): unmount of a mount not "
		    "darwin.ko's: refused\n", td->td_proc->p_pid,
		    td->td_proc->p_comm);
		return (EPERM);
	}
	saved = darwin_mount_cred_host(td);
	error = kern_unmount(td, (const char *)a[0],
	    (a[1] & D_MNT_FORCE) != 0 ? MNT_FORCE : 0);
	darwin_mount_cred_restore(td, saved);
	darwin_log("darwin: pid %d (%s): unmount of a tmpfs disk: %d\n",
	    td->td_proc->p_pid, td->td_proc->p_comm, error);
	return (error);
}
