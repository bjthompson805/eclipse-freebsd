/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Darwin file and memory system calls whose arguments or structures differ
 * from FreeBSD's: open flags, AT_* values, struct stat64, mmap flags,
 * madvise advice, fcntl commands; plus the Mach VM traps and a few calls
 * dyld makes at startup (code signing, SIP). Constants are from xnu's
 * bsd/sys/{fcntl,mman,stat}.h, compared against FreeBSD's.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/capsicum.h>
#include <sys/dirent.h>
#include <sys/extattr.h>
#include <sys/fcntl.h>
#include <sys/file.h>
#include <sys/filedesc.h>
#include <sys/ioccom.h>
#include <sys/limits.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/mutex.h>
#include <sys/namei.h>
#include <sys/proc.h>
#include <sys/jail.h>
#include <sys/random.h>
#include <sys/resourcevar.h>
#include <sys/rwlock.h>
#include <sys/stat.h>
#include <sys/syscallsubr.h>
#include <sys/sysctl.h>
#include <sys/sysent.h>
#include <sys/sysproto.h>
#include <sys/unistd.h>
#include <sys/uuid.h>
#include <sys/vnode.h>

#include <vm/vm.h>
#include <vm/vm_param.h>
#include <vm/pmap.h>
#include <vm/vm_extern.h>
#include <vm/vm_map.h>
#include <vm/vm_object.h>

#include <fs/nullfs/null.h>

#include <compat/darwin/darwin.h>

/* ---- open(2) flags and AT_* values ---- */

#define	D_O_NOCTTY		0x00020000
#define	D_O_EVTONLY		0x00008000
#define	D_O_DIRECTORY		0x00100000
#define	D_O_SYMLINK		0x00200000
#define	D_O_DSYNC		0x00400000
#define	D_O_CLOEXEC		0x01000000
#define	D_O_CLOFORK		0x08000000
#define	D_O_NOFOLLOW_ANY	0x20000000

#define	D_AT_FDCWD		(-2)
#define	D_AT_EACCESS		0x0010
#define	D_AT_SYMLINK_NOFOLLOW	0x0020
#define	D_AT_SYMLINK_FOLLOW	0x0040
#define	D_AT_REMOVEDIR		0x0080

static int
darwin_oflags(int f)
{
	/* O_ACCMODE .. O_EXCL (0x0fff) are the same on both. */
	int r = f & 0x0fff;

	if (f & D_O_NOCTTY)
		r |= O_NOCTTY;
	if (f & D_O_DIRECTORY)
		r |= O_DIRECTORY;
	if (f & D_O_SYMLINK)		/* a link: darwin_kern_openat */
		r |= O_NOFOLLOW;
	if (f & D_O_DSYNC)
		r |= O_DSYNC;
	if (f & D_O_CLOEXEC)
		r |= O_CLOEXEC;
	if (f & D_O_CLOFORK)
		r |= O_CLOFORK;
	if (f & D_O_NOFOLLOW_ANY)
		r |= O_NOFOLLOW;
	/* O_EVTONLY: an open only for events, read-only here. */
	return (r);
}

/*
 * Whether descriptor fd is the directory of the process's own Sandbox
 * profile, closed to it now that the profile is applied (darwin_cs.c,
 * call 261).
 */
static bool
darwin_vault_closed(struct thread *td, int fd)
{
	struct file *fp;
	struct vattr va;
	struct vnode *vp;
	uint64_t dev, ino;
	bool closed;

	if (!darwin_pdata_vault(td->td_proc, 0, &dev, &ino))
		return (false);
	if (getvnode(td, fd, &cap_no_rights, &fp) != 0)
		return (false);
	vp = fp->f_vnode;
	closed = false;
	if (vp->v_type == VDIR) {
		vn_lock(vp, LK_SHARED | LK_RETRY);
		closed = VOP_GETATTR(vp, &va, td->td_ucred) == 0 &&
		    va.va_fsid == dev && va.va_fileid == ino;
		VOP_UNLOCK(vp);
	}
	fdrop(fp, td);
	return (closed);
}

/*
 * An open with Darwin's flags.  O_SYMLINK opens a symbolic link itself,
 * and anything else as without it (xnu): FreeBSD's O_NOFOLLOW fails on a
 * link (EMLINK), and then the link is opened with O_PATH.  O_PATH for
 * every O_SYMLINK open made the descriptor of a file unreadable (EBADF):
 * ditto's copies (copyfile) open their sources so, and createhomedir's
 * copy of the user template failed.
 */
int
darwin_kern_openat(struct thread *td, int fd, const char *path,
    enum uio_seg seg, int dflags, int mode)
{
	int error, flags;

	flags = darwin_oflags(dflags);
	error = kern_openat(td, fd, path, seg, flags, mode);
	if (error == EMLINK && (dflags & D_O_SYMLINK) != 0)
		error = kern_openat(td, fd, path, seg,
		    (flags & ~(O_ACCMODE | O_CREAT | O_EXCL | O_TRUNC)) |
		    O_PATH, mode);
	if (error == 0 && darwin_vault_closed(td, (int)td->td_retval[0])) {
		(void)kern_close(td, (int)td->td_retval[0]);
		td->td_retval[0] = 0;
		error = EPERM;
	}
	return (error);
}

/* Back to Darwin's flags, for F_GETFL. */
static int
darwin_oflags_out(int r)
{
	int f = r & 0x0fff;

	if (r & O_NOCTTY)
		f |= D_O_NOCTTY;
	if (r & O_DIRECTORY)
		f |= D_O_DIRECTORY;
	if (r & O_DSYNC)
		f |= D_O_DSYNC;
	return (f);
}

int
darwin_atfd(int fd)
{

	return (fd == D_AT_FDCWD ? AT_FDCWD : fd);
}

static int
darwin_atflags(int f)
{
	int r = 0;

	if (f & D_AT_EACCESS)
		r |= AT_EACCESS;
	if (f & D_AT_SYMLINK_NOFOLLOW)
		r |= AT_SYMLINK_NOFOLLOW;
	if (f & D_AT_SYMLINK_FOLLOW)
		r |= AT_SYMLINK_FOLLOW;
	if (f & D_AT_REMOVEDIR)
		r |= AT_REMOVEDIR;
	return (r);
}

/* open(path, flags, mode), open_nocancel */
int
darwin_open(struct thread *td, void *argp)
{
	register_t *a = argp;

	return (darwin_kern_openat(td, AT_FDCWD, (const char *)a[0],
	    UIO_USERSPACE, (int)a[1], (int)a[2]));
}

/* SDK sys/fcntl.h, xnu kern_guarded.c */
#define	D_O_CLOEXEC		0x01000000
#define	D_GUARD_DUP		(1u << 1)
/* CLOSE, DUP, SOCKET_IPC, FILEPORT, WRITE */
#define	D_GUARD_ALL		0x1fu

/*
 * guarded_open_np(path, guard, guardflags, flags, mode) (441): xnu's checks
 * (O_CLOEXEC, GUARD_DUP among known guard flags, a guard to read that isn't
 * 0), then an open.  The guard itself isn't kept or enforced (my choice, as
 * guarded_kqueue_np's): FreeBSD descriptors have none, and a program that
 * honours its own guards never trips them.  Apple's launchd opens its
 * LaunchDaemons directories with it.
 */
int
darwin_guarded_open_np(struct thread *td, void *argp)
{
	register_t *a = argp;
	u_int guardflags = (u_int)a[2];
	int flags = (int)a[3], error;
	uint64_t guard;

	if ((flags & D_O_CLOEXEC) == 0 || (guardflags & D_GUARD_DUP) == 0 ||
	    (guardflags & ~D_GUARD_ALL) != 0)
		return (EINVAL);
	if ((error = copyin((void *)a[1], &guard, sizeof(guard))) != 0)
		return (error);
	if (guard == 0)
		return (EINVAL);
	return (darwin_kern_openat(td, AT_FDCWD, (const char *)a[0],
	    UIO_USERSPACE, flags, (int)a[4]));
}

/*
 * guarded_close_np(fd, guard) (442): the guard is read (EFAULT), as xnu
 * does, then the descriptor closed; guards aren't kept, so there is none to
 * match (see guarded_open_np).
 */
int
darwin_guarded_close_np(struct thread *td, void *argp)
{
	register_t *a = argp;
	uint64_t guard;
	int error;

	if ((error = copyin((void *)a[1], &guard, sizeof(guard))) != 0)
		return (error);
	return (kern_close(td, (int)a[0]));
}

#define	D_GUARD_CLOSE		(1u << 0)
#define	D_FD_CLOEXEC		1
#define	D_FD_CLOFORK		2

/*
 * change_fdguard_np(fd, guard, guardflags, nguard, nguardflags, fdflagsp)
 * (444): xnu's argument checks (the guards read, a new guard not 0, with
 * GUARD_DUP among known flags; no new flags without a new guard), the
 * descriptor's old FD_CLOEXEC/FD_CLOFORK copied out to *fdflagsp, and the
 * flags a guard changes: guarding makes it close-on-exec, and close-on-
 * fork with GUARD_CLOSE (or, replacing a guard, FD_CLOFORK in *fdflagsp);
 * unguarding sets them from *fdflagsp.  Guards aren't kept (see
 * guarded_open_np), so the old guard isn't matched, and a call can't
 * tell guarding from replacing a guard.  Network.framework guards its
 * NECP descriptor with it.
 */
int
darwin_change_fdguard_np(struct thread *td, void *argp)
{
	register_t *a = argp;
	struct filedesc *fdp = td->td_proc->p_fd;
	struct filedescent *fde;
	u_int nguardflags = (u_int)a[4];
	uint64_t guard = 0, nguard = 0;
	int fd = (int)a[0], nfdflags = 0, ofl = 0, error;

	if (a[1] != 0 &&
	    (error = copyin((void *)a[1], &guard, sizeof(guard))) != 0)
		return (error);
	if (a[3] != 0 &&
	    (error = copyin((void *)a[3], &nguard, sizeof(nguard))) != 0)
		return (error);
	if (a[5] != 0 &&
	    (error = copyin((void *)a[5], &nfdflags, sizeof(nfdflags))) != 0)
		return (error);
	if (a[3] != 0) {
		if (nguard == 0 || (nguardflags & D_GUARD_DUP) == 0 ||
		    (nguardflags & ~D_GUARD_ALL) != 0)
			return (EINVAL);
	} else if (nguardflags != 0 || a[1] == 0)
		return (EINVAL);	/* unguarding needs the guard */

	FILEDESC_XLOCK(fdp);
	if ((fde = fdeget_noref(fdp, fd)) == NULL) {
		FILEDESC_XUNLOCK(fdp);
		return (EBADF);
	}
	if (fde->fde_flags & UF_EXCLOSE)
		ofl |= D_FD_CLOEXEC;
	if (fde->fde_flags & UF_FOCLOSE)
		ofl |= D_FD_CLOFORK;
	if (a[3] != 0) {
		fde->fde_flags |= UF_EXCLOSE;
		if ((nguardflags & D_GUARD_CLOSE) != 0 ||
		    (a[1] != 0 && (nfdflags & D_FD_CLOFORK) != 0))
			fde->fde_flags |= UF_FOCLOSE;
	} else {
		fde->fde_flags &= ~(UF_EXCLOSE | UF_FOCLOSE);
		if (nfdflags & D_FD_CLOEXEC)
			fde->fde_flags |= UF_EXCLOSE;
		if (nfdflags & D_FD_CLOFORK)
			fde->fde_flags |= UF_FOCLOSE;
	}
	FILEDESC_XUNLOCK(fdp);
	if (a[5] != 0)
		error = copyout(&ofl, (void *)a[5], sizeof(ofl));
	return (error);
}

/*
 * guarded_open_dprotected_np(path, guard, guardflags, flags, dpclass,
 * dpflags, mode) (484): guarded_open_np's checks and open; nothing is
 * protected here (APFS's classes are keyed to the user's keybag), so
 * dpclass and dpflags are taken and ignored (only F_SETPROTECTIONCLASS
 * keeps a class, darwin_protclass).  SQLite opens its databases this way.
 */
int
darwin_guarded_open_dprotected_np(struct thread *td, void *argp)
{
	register_t *a = argp;
	register_t b[5] = { a[0], a[1], a[2], a[3], a[6] };

	return (darwin_guarded_open_np(td, b));
}

/*
 * open_dprotected_np(path, flags, class, dpflags, mode) (216): open, with a
 * data protection class there is none of here (see
 * guarded_open_dprotected_np), taken and ignored. containermanagerd
 * creates its files this way, and exited at once without it (every app
 * sandbox's container lookup then failed: airportd, and the Language
 * Chooser waiting on airportd).
 */
int
darwin_open_dprotected_np(struct thread *td, void *argp)
{
	register_t *a = argp;
	register_t b[3] = { a[0], a[1], a[4] };

	return (darwin_open(td, b));
}

/*
 * openat_dprotected_np(fd, path, flags, class, dpflags, mode) (218, xnu
 * 10002 on; "old lstatv" before): openat, the class ignored as above.
 * Foundation's atomic writes with a file protection open their temporary
 * file this way: iconservicesagent's __cache_info__ was never written
 * (NSCocoaErrorDomain 512), so every login reset its icon cache and drew
 * every icon again, on a GPU host with nothing compiled yet.
 */
int
darwin_openat_dprotected_np(struct thread *td, void *argp)
{
	register_t *a = argp;
	register_t b[4] = { a[0], a[1], a[2], a[5] };

	return (darwin_openat(td, b));
}

/*
 * __pthread_chdir(path) (348), __pthread_fchdir(fd) (349): a current
 * directory for the calling thread alone; fd -1, the process's again (EBADF
 * if the thread had none).  A child it forks starts there, as in xnu.
 *
 * Spotlight makes each file of an index so: into the index's directory,
 * the file by its name, and back.  With ENOSYS no index was ever made, and
 * photolibraryd, asked to drop its index first, tried again at once without
 * end (34 times a second, 20 to 50% of a core).
 */
int
darwin_pthread_chdir(struct thread *td, void *argp)
{
	register_t *a = argp;

	return (kern_chdir1(td, (const char *)a[0], UIO_USERSPACE, true));
}

int
darwin_pthread_fchdir(struct thread *td, void *argp)
{
	register_t *a = argp;

	if ((int)a[0] == -1) {
		if (td->td_pwd == NULL)
			return (EBADF);
		pwd_chdir_thread(td, NULL);
		return (0);
	}
	return (kern_fchdir(td, (int)a[0], true));
}

/*
 * guarded_write_np(fd, guard, buf, nbyte) (485), guarded_pwrite_np(fd,
 * guard, buf, nbyte, offset) (486), guarded_writev_np(fd, guard, iov,
 * iovcnt) (487): the guard is read (EFAULT), as xnu does, then the write;
 * guards aren't kept, so there is none to match (see guarded_open_np).
 * SQLite writes its guarded database and journal files through these.
 */
int
darwin_guarded_write_np(struct thread *td, void *argp)
{
	register_t *a = argp;
	struct write_args wa;
	uint64_t guard;
	int error;

	if ((error = copyin((void *)a[1], &guard, sizeof(guard))) != 0)
		return (error);
	wa.fd = (int)a[0];
	wa.buf = (const void *)a[2];
	wa.nbyte = (size_t)a[3];
	return (sys_write(td, &wa));
}

int
darwin_guarded_pwrite_np(struct thread *td, void *argp)
{
	register_t *a = argp;
	struct pwrite_args pa;
	uint64_t guard;
	int error;

	if ((error = copyin((void *)a[1], &guard, sizeof(guard))) != 0)
		return (error);
	pa.fd = (int)a[0];
	pa.buf = (const void *)a[2];
	pa.nbyte = (size_t)a[3];
	pa.offset = (off_t)a[4];
	return (sys_pwrite(td, &pa));
}

int
darwin_guarded_writev_np(struct thread *td, void *argp)
{
	register_t *a = argp;
	struct writev_args wa;
	uint64_t guard;
	int error;

	if ((error = copyin((void *)a[1], &guard, sizeof(guard))) != 0)
		return (error);
	wa.fd = (int)a[0];
	wa.iovp = (struct iovec *)a[2];
	wa.iovcnt = (u_int)a[3];
	return (sys_writev(td, &wa));
}

/* openat(fd, path, flags, mode), openat_nocancel */
int
darwin_openat(struct thread *td, void *argp)
{
	register_t *a = argp;

	return (darwin_kern_openat(td, darwin_atfd((int)a[0]),
	    (const char *)a[1], UIO_USERSPACE, (int)a[2], (int)a[3]));
}

/* ---- struct stat64 ---- */

struct darwin_timespec {
	int64_t		tv_sec;
	int64_t		tv_nsec;
};

struct darwin_stat64 {
	int32_t		st_dev;
	uint16_t	st_mode;
	uint16_t	st_nlink;
	uint64_t	st_ino;
	uint32_t	st_uid;
	uint32_t	st_gid;
	int32_t		st_rdev;
	struct darwin_timespec st_atimespec;
	struct darwin_timespec st_mtimespec;
	struct darwin_timespec st_ctimespec;
	struct darwin_timespec st_birthtimespec;
	int64_t		st_size;
	int64_t		st_blocks;
	int32_t		st_blksize;
	uint32_t	st_flags;
	uint32_t	st_gen;
	int32_t		st_lspare;
	int64_t		st_qspare[2];
};
CTASSERT(sizeof(struct darwin_stat64) == 144);

/*
 * File ids, as Darwin shows them.  On APFS and HFS a volume's root
 * directory has id 2 (and its parent 1), and Apple's code counts on it:
 * CoreServices' bookmarks walk from a file up to the directory with id 2
 * and keep the names passed as the path on the volume.  A ZFS dataset's
 * root is some other object (34), and 2 is whatever was made first: in the
 * Apple root /System, so every bookmark below it lost "/System/<dir>",
 * resolved "stale", and pkd, imklaunchagent and fskitd had lsd register
 * the same applications again without end.
 *
 * So the two ids trade places: the root directory is shown as 2, and the
 * object that really is 2 as the root's id.  The swap is its own inverse
 * (fsgetpath takes ids back with it).  A nullfs mount (a firmlink) shows
 * its lower file system's ids, so it swaps with the lower root's id; the
 * firmlink's own top directory is no volume root on a Mac either.
 *
 * Root ids are kept by the mount's f_fsid.val[0], which is also st_dev;
 * a device no mount has (pipes, sockets) is kept as "no swap".  An id
 * given out again to a file system with another root would be stale
 * (my choice not to track unmounts: ZFS's fsids come from the dataset's
 * guid, and tmpfs and devfs roots are 2 already).
 */
#define	DARWIN_ROOTID_N		64
static struct {
	uint32_t	dev;
	bool		valid;
	uint64_t	root;
} darwin_rootids[DARWIN_ROOTID_N];
static u_int darwin_rootid_next;
static struct mtx darwin_rootid_mtx;
MTX_SYSINIT(darwin_rootid, &darwin_rootid_mtx, "darwin rootid", MTX_DEF);

static bool
darwin_rootid_cached(uint32_t dev, uint64_t *rootp)
{
	u_int i;
	bool found = false;

	mtx_lock(&darwin_rootid_mtx);
	for (i = 0; i < DARWIN_ROOTID_N; i++)
		if (darwin_rootids[i].valid && darwin_rootids[i].dev == dev) {
			*rootp = darwin_rootids[i].root;
			found = true;
			break;
		}
	mtx_unlock(&darwin_rootid_mtx);
	return (found);
}

static void
darwin_rootid_keep(uint32_t dev, uint64_t root)
{
	u_int i;

	mtx_lock(&darwin_rootid_mtx);
	i = darwin_rootid_next++ % DARWIN_ROOTID_N;
	darwin_rootids[i].dev = dev;
	darwin_rootids[i].root = root;
	darwin_rootids[i].valid = true;
	mtx_unlock(&darwin_rootid_mtx);
}

/*
 * The id of mp's root directory (of the lower one's for nullfs).  Locks
 * the root vnode: the caller holds no vnode lock.
 */
static uint64_t
darwin_rootid(struct mount *mp)
{
	struct vnode *vp;
	struct vattr va;
	uint64_t root = 2;
	uint32_t dev = mp->mnt_stat.f_fsid.val[0];

	if (darwin_rootid_cached(dev, &root))
		return (root);
	if (strcmp(mp->mnt_stat.f_fstypename, "nullfs") == 0 &&
	    mp->mnt_data != NULL)
		mp = MOUNTTONULLMOUNT(mp)->nullm_vfs;
	if (VFS_ROOT(mp, LK_SHARED, &vp) != 0)
		return (2);
	if (VOP_GETATTR(vp, &va, curthread->td_ucred) == 0)
		root = va.va_fileid;
	vput(vp);
	darwin_rootid_keep(dev, root);
	return (root);
}

static uint64_t
darwin_fileid_swap(uint64_t root, uint64_t id)
{

	if (id == root)
		return (2);
	return (id == 2 ? root : id);
}

/*
 * An id of a file on mp, as Darwin shows it (or, from Darwin, as the file
 * system has it).  With a vnode locked, only after darwin_fileid_prime().
 */
uint64_t
darwin_fileid(struct mount *mp, uint64_t id)
{

	return (darwin_fileid_swap(darwin_rootid(mp), id));
}

void
darwin_fileid_prime(struct mount *mp)
{

	(void)darwin_rootid(mp);
}

/*
 * Firmlinks.  A Mac's /Users, /Applications, /private ... are firmlinks
 * into the Data volume: no mounts, their files on the Data volume, with its
 * device (st_dev, getattrlist's DEVID and FSID) and its statfs, and
 * getfsstat lists no such thing.  Here each is a nullfs mount of a
 * directory of the Data volume's dataset (darwin_apfs_sys_device), with
 * its own fsid; listed, each was one more /dev/disk3s5.  CarbonCore keeps
 * its volumes by BSD name, so no device of disk3s5's, not even the Data
 * volume's own, had a volume reference number, and DesktopServices crashed
 * on the home folder's node (TGlobalNodes::HomeNode): every open and save
 * panel's service died at its start.  So they are shown as on a Mac.
 */
bool
darwin_firmlink(struct thread *td, struct mount *mp)
{

	return (mp != NULL && mp->mnt_data != NULL &&
	    strcmp(mp->mnt_stat.f_fstypename, "nullfs") == 0 &&
	    darwin_apfs_sys_device(td, &mp->mnt_stat) != NULL);
}

/* mp, or for a firmlink the Data volume's mount it is of. */
struct mount *
darwin_firmlink_volume(struct thread *td, struct mount *mp)
{

	return (darwin_firmlink(td, mp) ? MOUNTTONULLMOUNT(mp)->nullm_vfs :
	    mp);
}

/*
 * A path on the Data volume (the caller's view: "/System/Volumes/Data/
 * Users/x") as a Mac gives it: through the firmlink that covers it
 * ("/Users/x"), as xnu's build_path does unless asked not to.  A file
 * found by its id (fsgetpath, /.vol) is the Data volume's own vnode here,
 * not the firmlink mount's, and its path came out as the former: the
 * Finder took the home folder it had found that way for another folder
 * than the user's home, and its sidebar's checkbox for it went off again.
 * Returns the path to free (M_TEMP), or NULL for a path no firmlink covers.
 */
char *
darwin_firmlink_path(struct thread *td, const char *path)
{
	struct prison *pr = td->td_ucred->cr_prison;
	struct mount *mp;
	const char *from, *on;
	char *res;
	size_t plen, flen, best = 0;

	if (!jailed(td->td_ucred))
		return (NULL);
	plen = strcmp(pr->pr_path, "/") == 0 ? 0 : strlen(pr->pr_path);
	res = malloc(MAXPATHLEN, M_TEMP, M_WAITOK);
	mtx_lock(&mountlist_mtx);
	TAILQ_FOREACH(mp, &mountlist, mnt_list) {
		if (!darwin_firmlink(td, mp))
			continue;
		from = mp->mnt_stat.f_mntfromname;
		on = mp->mnt_stat.f_mntonname;
		if (strncmp(from, pr->pr_path, plen) != 0 ||
		    strncmp(on, pr->pr_path, plen) != 0)
			continue;
		from += plen;
		on += plen;
		flen = strlen(from);
		/* the longest source directory that holds the path */
		if (flen <= best || strncmp(path, from, flen) != 0 ||
		    (path[flen] != '/' && path[flen] != '\0') ||
		    strlen(on) + strlen(path + flen) >= MAXPATHLEN)
			continue;
		snprintf(res, MAXPATHLEN, "%s%s", on, path + flen);
		best = flen;
	}
	mtx_unlock(&mountlist_mtx);
	if (best == 0) {
		free(res, M_TEMP);
		return (NULL);
	}
	return (res);
}

/*
 * A device (a mount's f_fsid.val[0]) as Darwin shows it: a firmlink's is
 * its volume's.  stat is frequent: kept, by device, as the root ids are.
 *
 * So is a nullfs mount's in the Darling root (the host's /tmp).  A directory
 * of it is reached both ways: a process started there has the host's own
 * vnode as its working directory, and its path is looked up in the Darling
 * root, through the mount.  With two devices they were different files, and
 * getcwd(3), which compares them, failed.
 */
#define	DARWIN_DEVVIEW_N	64
static struct {
	uint32_t	dev, view;
	bool		jailed;
	bool		valid;
} darwin_devviews[DARWIN_DEVVIEW_N];
static u_int darwin_devview_next;

/* mp is a nullfs mount in the Darling root. */
static bool
darwin_darling_nullfs(struct mount *mp)
{
	size_t len = strlen(darwin_darling_root);

	return (mp->mnt_data != NULL &&
	    strcmp(mp->mnt_stat.f_fstypename, "nullfs") == 0 &&
	    strncmp(mp->mnt_stat.f_mntonname, darwin_darling_root, len) == 0 &&
	    mp->mnt_stat.f_mntonname[len] == '/');
}

uint32_t
darwin_dev_view(struct thread *td, uint32_t dev)
{
	struct mount *mp;
	uint32_t view = dev;
	u_int i;
	bool injail = jailed(td->td_ucred);

	mtx_lock(&darwin_rootid_mtx);
	for (i = 0; i < DARWIN_DEVVIEW_N; i++)
		if (darwin_devviews[i].valid && darwin_devviews[i].dev == dev &&
		    darwin_devviews[i].jailed == injail) {
			view = darwin_devviews[i].view;
			mtx_unlock(&darwin_rootid_mtx);
			return (view);
		}
	mtx_unlock(&darwin_rootid_mtx);
	mtx_lock(&mountlist_mtx);
	TAILQ_FOREACH(mp, &mountlist, mnt_list)
		if ((uint32_t)mp->mnt_stat.f_fsid.val[0] == dev) {
			if (injail)
				mp = darwin_firmlink_volume(td, mp);
			else if (darwin_darling_nullfs(mp))
				mp = MOUNTTONULLMOUNT(mp)->nullm_vfs;
			view = (uint32_t)mp->mnt_stat.f_fsid.val[0];
			break;
		}
	mtx_unlock(&mountlist_mtx);
	/* (one jail shows firmlinks: the cache needn't know whose) */
	mtx_lock(&darwin_rootid_mtx);
	i = darwin_devview_next++ % DARWIN_DEVVIEW_N;
	darwin_devviews[i].dev = dev;
	darwin_devviews[i].view = view;
	darwin_devviews[i].jailed = injail;
	darwin_devviews[i].valid = true;
	mtx_unlock(&darwin_rootid_mtx);
	return (view);
}

/* The same from stat's st_dev. */
static uint64_t
darwin_fileid_dev(uint32_t dev, uint64_t id)
{
	struct mount *mp;
	uint64_t root;

	if (darwin_rootid_cached(dev, &root))
		return (darwin_fileid_swap(root, id));
	mtx_lock(&mountlist_mtx);
	TAILQ_FOREACH(mp, &mountlist, mnt_list)
		if ((uint32_t)mp->mnt_stat.f_fsid.val[0] == dev)
			break;
	if (mp == NULL) {
		mtx_unlock(&mountlist_mtx);
		darwin_rootid_keep(dev, 2);
		return (id);
	}
	/* drops mountlist_mtx */
	if (vfs_busy(mp, MBF_MNTLSTLOCK) != 0)
		return (id);
	root = darwin_rootid(mp);
	vfs_unbusy(mp);
	return (darwin_fileid_swap(root, id));
}

static int
darwin_stat_out(const struct stat *sb, void *uaddr)
{
	struct darwin_stat64 ds;
	uint32_t dev;

	memset(&ds, 0, sizeof(ds));
	/* (a firmlink's file is on its volume: darwin_dev_view) */
	dev = darwin_dev_view(curthread, (uint32_t)sb->st_dev);
	ds.st_dev = DARWIN_DEV(dev);
	ds.st_mode = sb->st_mode;
	ds.st_nlink = MIN(sb->st_nlink, UINT16_MAX);
	ds.st_ino = darwin_fileid_dev(dev, sb->st_ino);
	ds.st_uid = sb->st_uid;
	ds.st_gid = sb->st_gid;
	ds.st_rdev = (int32_t)sb->st_rdev;
	ds.st_atimespec.tv_sec = sb->st_atim.tv_sec;
	ds.st_atimespec.tv_nsec = sb->st_atim.tv_nsec;
	ds.st_mtimespec.tv_sec = sb->st_mtim.tv_sec;
	ds.st_mtimespec.tv_nsec = sb->st_mtim.tv_nsec;
	ds.st_ctimespec.tv_sec = sb->st_ctim.tv_sec;
	ds.st_ctimespec.tv_nsec = sb->st_ctim.tv_nsec;
	ds.st_birthtimespec.tv_sec = sb->st_birthtim.tv_sec;
	ds.st_birthtimespec.tv_nsec = sb->st_birthtim.tv_nsec;
	ds.st_size = sb->st_size;
	ds.st_blocks = sb->st_blocks;
	ds.st_blksize = sb->st_blksize;
	ds.st_flags = darwin_flags_out(sb->st_flags);	/* darwin_setattr.c */
	ds.st_gen = sb->st_gen;
	return (copyout(&ds, uaddr, sizeof(ds)));
}

/* stat64(path, ub) */
int
darwin_stat64(struct thread *td, void *argp)
{
	register_t *a = argp;
	struct stat sb;
	int error;

	error = kern_statat(td, 0, AT_FDCWD, (const char *)a[0],
	    UIO_USERSPACE, &sb);
	return (error != 0 ? error : darwin_stat_out(&sb, (void *)a[1]));
}

/* lstat64(path, ub) */
int
darwin_lstat64(struct thread *td, void *argp)
{
	register_t *a = argp;
	struct stat sb;
	int error;

	error = kern_statat(td, AT_SYMLINK_NOFOLLOW, AT_FDCWD,
	    (const char *)a[0], UIO_USERSPACE, &sb);
	return (error != 0 ? error : darwin_stat_out(&sb, (void *)a[1]));
}

/* fstat64(fd, ub) */
int
darwin_fstat64(struct thread *td, void *argp)
{
	register_t *a = argp;
	struct stat sb;
	int error;

	error = kern_fstat(td, (int)a[0], &sb);
	return (error != 0 ? error : darwin_stat_out(&sb, (void *)a[1]));
}

/* fstatat64(fd, path, ub, flag) */
int
darwin_fstatat64(struct thread *td, void *argp)
{
	register_t *a = argp;
	struct stat sb;
	int error;

	error = kern_statat(td, darwin_atflags((int)a[3]),
	    darwin_atfd((int)a[0]), (const char *)a[1], UIO_USERSPACE, &sb);
	return (error != 0 ? error : darwin_stat_out(&sb, (void *)a[2]));
}

/*
 * stat64_extended(path, ub, xsecurity, xsecurity_size), lstat64_extended,
 * fstat64_extended (341-343): stat64 plus the file's ACL as a kauth filesec.
 * No ACL is reported here (my choice: FreeBSD's ACLs aren't translated), so
 * *xsecurity_size gets 0, as xnu stores for a file without one
 * (KAUTH_FILESEC_NONE).
 */
static int
darwin_stat_extended(struct thread *td, register_t *a,
    int (*statfn)(struct thread *, void *))
{
	uint64_t zero = 0;
	int error;

	if ((error = statfn(td, a)) != 0)
		return (error);
	if (a[2] != 0 && a[3] != 0)
		error = copyout(&zero, (void *)a[3], sizeof(zero));
	return (error);
}

int
darwin_stat64_extended(struct thread *td, void *argp)
{

	return (darwin_stat_extended(td, argp, darwin_stat64));
}

int
darwin_lstat64_extended(struct thread *td, void *argp)
{

	return (darwin_stat_extended(td, argp, darwin_lstat64));
}

int
darwin_fstat64_extended(struct thread *td, void *argp)
{

	return (darwin_stat_extended(td, argp, darwin_fstat64));
}

/*
 * chmod_extended(path, uid, gid, mode, xsecurity) (282) and
 * fchmod_extended(fd, uid, gid, mode, xsecurity) (283), as xnu-7195
 * vfs_syscalls.c: the owner unless KAUTH_UID_NONE, the group unless
 * KAUTH_GID_NONE, the mode (& ALLPERMS) unless -1. xsecurity is a kauth
 * filesec ACL; ACLs aren't translated here (see stat64_extended), so the
 * values that set none are accepted -- NULL, _FILESEC_REMOVE_ACL (1) and,
 * for fchmod_extended, -1 -- and a real ACL is ENOTSUP (my choice).
 */
#define	D_KAUTH_UID_NONE	(~(uid_t)0 - 100)
#define	D_KAUTH_GID_NONE	(~(gid_t)0 - 100)

static int
darwin_chmod_extended_at(struct thread *td, int fd, const char *path,
    enum uio_seg seg, int flag, register_t *a)
{
	uid_t uid = (uid_t)a[1];
	gid_t gid = (gid_t)a[2];
	int mode = (int)a[3];
	uintptr_t xsec = (uintptr_t)a[4];
	int error;

	if (xsec != 0 && xsec != 1 && xsec != (uintptr_t)-1)
		return (ENOTSUP);
	if (uid != D_KAUTH_UID_NONE || gid != D_KAUTH_GID_NONE) {
		error = kern_fchownat(td, fd, path, seg,
		    uid != D_KAUTH_UID_NONE ? uid : (uid_t)-1,
		    gid != D_KAUTH_GID_NONE ? gid : (gid_t)-1, flag);
		if (error != 0)
			return (error);
	}
	if (mode != -1)
		return (kern_fchmodat(td, fd, path, seg, mode & ALLPERMS,
		    flag));
	return (0);
}

int
darwin_chmod_extended(struct thread *td, void *argp)
{
	register_t *a = argp;

	return (darwin_chmod_extended_at(td, AT_FDCWD, (const char *)a[0],
	    UIO_USERSPACE, 0, a));
}

int
darwin_fchmod_extended(struct thread *td, void *argp)
{
	register_t *a = argp;

	return (darwin_chmod_extended_at(td, (int)a[0], "", UIO_SYSSPACE,
	    AT_EMPTY_PATH, a));
}

/* gettid(uidp, gidp): no per-thread identity here; xnu then says ESRCH. */
int
darwin_gettid(struct thread *td __unused, void *argp __unused)
{

	return (ESRCH);
}

/* ---- mmap(2), madvise(2) ---- */

#define	D_MAP_SHARED		0x0001
#define	D_MAP_PRIVATE		0x0002
#define	D_MAP_FIXED		0x0010
#define	D_MAP_HASSEMAPHORE	0x0200
#define	D_MAP_JIT		0x0800
#define	D_MAP_ANON		0x1000

/*
 * A hint without MAP_FIXED, as xnu takes it (bsd/kern/kern_mman.c mmap:
 * VM_FLAGS_ANYWHERE from the hint rounded to a page, vm_map_enter's search
 * starting there; an anonymous mapping with no room above the hint is
 * retried from the bottom of the map). FreeBSD's kern_mmap instead moves a
 * hint between the text and the end of the largest possible heap past that
 * heap, a rule xnu keeps under #ifdef notyet: WoW's loader unmaps its own
 * __TEXT and maps it again with that address as the hint, and traps when it
 * gets another. So: the first free range at or above the hint, mapped
 * MAP_FIXED | MAP_EXCL (another thread may take it in between: then the
 * search is made again).
 */
static int
darwin_mmap_hinted(struct thread *td, struct mmap_req *mr)
{
	vm_map_t map = &td->td_proc->p_vmspace->vm_map;
	const vm_offset_t pageoff = mr->mr_pos & PAGE_MASK;
	const vm_size_t size = round_page(mr->mr_len + pageoff);
	vm_offset_t start, addr;
	bool bottom = false;
	int error;

	if (mr->mr_len == 0 || size < mr->mr_len)
		return (kern_mmap(td, mr));
	start = MAX(round_page(mr->mr_hint), vm_map_min(map));
	for (int tries = 0; tries < 8; tries++) {
		/* Not the read lock: the search rearranges the map's tree. */
		vm_map_lock(map);
		addr = vm_map_findspace(map, start, size);
		vm_map_unlock(map);
		if (addr < start || addr + size > vm_map_max(map) ||
		    addr + size < addr) {
			if (bottom || (mr->mr_flags & MAP_ANON) == 0)
				return (ENOMEM);
			start = vm_map_min(map);
			bottom = true;
			continue;
		}
		struct mmap_req fixed = *mr;
		fixed.mr_hint = addr + pageoff;
		fixed.mr_flags |= MAP_FIXED | MAP_EXCL;
		error = kern_mmap(td, &fixed);
		if (error != ENOMEM)
			return (error);
	}
	return (ENOMEM);
}

/*
 * xnu's mmap and mprotect imply read access for write or execute access
 * ("the hardware currently does not support writing without
 * read-before-write, or execution-without-read"), and Darwin programs
 * count on it: Biome maps its frame store segments' headers PROT_WRITE
 * alone and reads them, which FreeBSD, honouring write-only, answered with
 * SIGBUS (NotificationCenter, biomed and siriknowledged crashing once a
 * new segment existed).
 */
static int
darwin_imply_read(int prot)
{

	if (prot & (PROT_WRITE | PROT_EXEC))
		prot |= PROT_READ;
	return (prot);
}

/* mprotect(addr, len, prot) */
int
darwin_mprotect(struct thread *td, void *argp)
{
	register_t *a = argp;

	return (kern_mprotect(td, (uintptr_t)a[0], (size_t)a[1],
	    darwin_imply_read((int)a[2]), 0));
}

/* mmap(addr, len, prot, flags, fd, pos) */
int
darwin_mmap(struct thread *td, void *argp)
{
	register_t *a = argp;
	int df = (int)a[3], flags = 0, fd = (int)a[4];

	flags = df & (D_MAP_SHARED | D_MAP_PRIVATE | D_MAP_FIXED |
	    D_MAP_HASSEMAPHORE);
	if (df & D_MAP_ANON) {
		flags |= MAP_ANON;
		/* Darwin passes a VM tag (VM_MAKE_TAG) or -1 as the fd. */
		fd = -1;
	}
	/*
	 * MAP_JIT: RWX is allowed for Darwin processes (no MAP_WXORX). The
	 * rest (NOCACHE, NORESERVE, RESILIENT_*, NOEXTEND) are hints.
	 */
	struct mmap_req mr = {
		.mr_hint = (vm_offset_t)a[0],
		.mr_len = (vm_size_t)a[1],
		.mr_prot = darwin_imply_read((int)a[2] &
		    (PROT_READ | PROT_WRITE | PROT_EXEC)),
		.mr_flags = flags,
		.mr_fd = fd,
		.mr_pos = (off_t)a[5],
	};
	if (mr.mr_hint != 0 && (flags & MAP_FIXED) == 0)
		return (darwin_mmap_hinted(td, &mr));
	return (kern_mmap(td, &mr));
}

#define	D_MADV_ZERO_WIRED_PAGES	6
#define	D_MADV_FREE_REUSABLE	7
#define	D_MADV_FREE_REUSE	8
#define	D_MADV_CAN_REUSE	9
#define	D_MADV_PAGEOUT		10
#define	D_MADV_ZERO		11

/*
 * MADV_ZERO (xnu vm_map_zero): the range reads as zeros afterwards, without
 * faulting pages in.  libmalloc's xzm clears every chunk it reuses this way
 * and bzeroes it itself only when the call fails, so a success that zeroes
 * nothing hands out stale memory as zeroed (lsd's CFRelease of a freed
 * chunk's free-list word).
 *
 * Done here for writable, non-executable, unwired mappings of anonymous
 * memory with no shadow chain: the range's pages, resident or swapped, are
 * dropped from the object and fault back zero-filled.  xnu refuses copy-on-
 * write entries too (KERN_NO_ACCESS, ENOTSUP); this also refuses an object
 * that shadows another or is shadowed, whose dropped pages would show the
 * other's.  ENOTSUP is what xnu documents for "zero it yourself".  Errors as
 * xnu's madvise: a hole EINVAL, no write or execute EPERM.
 */
static int
darwin_madvise_zero(struct thread *td, uintptr_t addr, size_t len)
{
	vm_map_t map = &td->td_proc->p_vmspace->vm_map;
	vm_map_entry_t entry, first;
	vm_object_t obj;
	vm_offset_t start, end, s, e;
	int error;

	start = trunc_page(addr);
	end = round_page(addr + len);
	if (addr + len < addr || end < start)
		return (EINVAL);
	if (start == end)
		return (0);
	if (start < vm_map_min(map) || end > vm_map_max(map))
		return (EINVAL);

	vm_map_lock_read(map);
	/* The whole range first, so nothing is dropped on an error. */
	if (!vm_map_lookup_entry(map, start, &first)) {
		vm_map_unlock_read(map);
		return (EINVAL);
	}
	error = 0;
	for (entry = first, s = start; s < end && error == 0;
	    entry = vm_map_entry_succ(entry)) {
		if (entry == &map->header || entry->start > s)
			error = EINVAL;			/* a hole */
		else if ((entry->protection & VM_PROT_WRITE) == 0 ||
		    (entry->protection & VM_PROT_EXECUTE) != 0)
			error = EPERM;
		else if ((entry->eflags & (MAP_ENTRY_IS_SUB_MAP |
		    MAP_ENTRY_NEEDS_COPY)) != 0 || entry->wired_count != 0)
			error = ENOTSUP;
		else
			s = entry->end;
	}
	for (entry = first, s = start; s < end && error == 0;
	    entry = vm_map_entry_succ(entry), s = e) {
		e = MIN(end, entry->end);
		if ((obj = entry->object.vm_object) == NULL)
			continue;		/* nothing faulted in yet */
		VM_OBJECT_WLOCK(obj);
		if ((obj->flags & (OBJ_ANON | OBJ_SWAP)) !=
		    (OBJ_ANON | OBJ_SWAP) || obj->backing_object != NULL ||
		    obj->shadow_count != 0)
			error = ENOTSUP;
		else
			vm_object_page_remove(obj,
			    OFF_TO_IDX(entry->offset + (s - entry->start)),
			    OFF_TO_IDX(entry->offset + (e - entry->start)), 0);
		VM_OBJECT_WUNLOCK(obj);
	}
	vm_map_unlock_read(map);
	return (error);
}

/* madvise(addr, len, behav) */
int
darwin_madvise(struct thread *td, void *argp)
{
	register_t *a = argp;
	int behav = (int)a[2];

	switch (behav) {
	case MADV_NORMAL:
	case MADV_RANDOM:
	case MADV_SEQUENTIAL:
	case MADV_WILLNEED:
	case MADV_DONTNEED:
	case MADV_FREE:
		break;
	case D_MADV_FREE_REUSABLE:
		behav = MADV_FREE;
		break;
	case D_MADV_ZERO:
		return (darwin_madvise_zero(td, (uintptr_t)a[0],
		    (size_t)a[1]));
	case D_MADV_ZERO_WIRED_PAGES:
	case D_MADV_FREE_REUSE:
	case D_MADV_CAN_REUSE:
	case D_MADV_PAGEOUT:
		return (0);
	default:
		return (EINVAL);	/* as xnu */
	}
	return (kern_madvise(td, (uintptr_t)a[0], (size_t)a[1], behav));
}

/* ---- fcntl(2) ---- */

#define	D_F_DUPFD		0
#define	D_F_GETFD		1
#define	D_F_SETFD		2
#define	D_F_GETFL		3
#define	D_F_SETFL		4
#define	D_F_GETOWN		5
#define	D_F_SETOWN		6
#define	D_F_GETLK		7
#define	D_F_SETLK		8
#define	D_F_SETLKW		9
#define	D_F_FLUSH_DATA		40
#define	D_F_PREALLOCATE		42
#define	D_F_RDADVISE		44
#define	D_F_RDAHEAD		45
#define	D_F_NOCACHE		48
#define	D_F_GETPATH		50
#define	D_F_FULLFSYNC		51
#define	D_F_ADDSIGS		59
#define	D_F_ADDFILESIGS		61
#define	D_F_GETPROTECTIONCLASS	63
#define	D_F_SETPROTECTIONCLASS	64
#define	D_F_DUPFD_CLOEXEC	67
#define	D_F_SETNOSIGPIPE	73
#define	D_F_GETNOSIGPIPE	74
#define	D_F_BARRIERFSYNC	85
#define	D_F_ADDFILESIGS_RETURN	97
#define	D_F_CHECK_LV		98
#define	D_F_SPECULATIVE_READ	101
#define	D_F_GETPATH_NOFIRMLINK	102
#define	D_F_OFD_SETLK		90
#define	D_F_OFD_SETLKW		91
#define	D_F_OFD_GETLK		92
#define	D_F_OFD_SETLKWTIMEOUT	93
#define	D_F_SETLKWTIMEOUT	10

/* Darwin's struct flock (sys/fcntl.h): FreeBSD's has an l_sysid more. */
struct darwin_flock {
	off_t	l_start;
	off_t	l_len;
	pid_t	l_pid;
	short	l_type;
	short	l_whence;
};
CTASSERT(sizeof(struct darwin_flock) == 24);

static int
darwin_flock_in(const void *uaddr, struct flock *fl)
{
	struct darwin_flock dfl;
	int error;

	if ((error = copyin(uaddr, &dfl, sizeof(dfl))) != 0)
		return (error);
	memset(fl, 0, sizeof(*fl));
	fl->l_start = dfl.l_start;
	fl->l_len = dfl.l_len;
	fl->l_pid = dfl.l_pid;
	fl->l_type = dfl.l_type;	/* F_RDLCK 1, F_UNLCK 2, F_WRLCK 3 */
	fl->l_whence = dfl.l_whence;
	return (0);
}

static int
darwin_flock_out(const struct flock *fl, void *uaddr)
{
	struct darwin_flock dfl;

	memset(&dfl, 0, sizeof(dfl));
	dfl.l_start = fl->l_start;
	dfl.l_len = fl->l_len;
	dfl.l_pid = fl->l_pid;
	dfl.l_type = fl->l_type;
	dfl.l_whence = fl->l_whence;
	return (copyout(&dfl, uaddr, sizeof(dfl)));
}

/*
 * F_GETLK, F_SETLK, F_SETLKW: process-owned (POSIX) locks, FreeBSD's,
 * with Darwin's flock layout (FreeBSD's is 8 bytes longer: F_GETLK used to
 * write past the caller's).
 */
static int
darwin_posix_lock(struct thread *td, int fd, int cmd, void *uaddr)
{
	struct flock fl;
	int error;

	if ((error = darwin_flock_in(uaddr, &fl)) != 0)
		return (error);
	error = kern_fcntl(td, fd, cmd, (intptr_t)&fl);
	if (error == 0 && cmd == F_GETLK)
		error = darwin_flock_out(&fl, uaddr);
	return (error);
}

/*
 * F_OFD_SETLK, F_OFD_SETLKW, F_OFD_GETLK (90-92): byte-range locks owned
 * by the open file description, as xnu's (bsd/kern/kern_descrip.c):
 * shared by its dups and children, released when its last descriptor
 * closes, conflicting with POSIX locks on the same file.  FreeBSD's
 * flock(2) locks are owned that way (VOP_ADVLOCK with the file as owner
 * and F_FLOCK; FHASLOCK has the last close release them), and its lock
 * code takes any range for them.  l_pid must be 0, as xnu checks;
 * F_OFD_GETLK answers -1 as the pid of an OFD lock in the way.  Apple's
 * SQLite probes for these, and falls back to lock directories
 * (<db>.lock) without them; a stale one left by a killed process then
 * kept trustd's databases "busy" for good.
 */
static int
darwin_ofd_do(struct thread *td, int fd, int cmd, struct flock flv,
    void *uaddr)
{
	struct flock fl = flv;
	struct file *fp;
	struct vnode *vp;
	off_t foffset;
	int error, flags;

	if (fl.l_pid != 0)
		return (EINVAL);
	error = fget(td, fd, &cap_flock_rights, &fp);
	if (error != 0)
		return (error);
	if (fp->f_type != DTYPE_VNODE || (vp = fp->f_vnode) == NULL) {
		error = EBADF;
		goto out;
	}
	if (fl.l_whence == SEEK_CUR) {
		foffset = foffset_get(fp);
		if (foffset < 0 || (fl.l_start > 0 &&
		    foffset > OFF_MAX - fl.l_start)) {
			error = EOVERFLOW;
			goto out;
		}
		fl.l_start += foffset;
		fl.l_whence = SEEK_SET;
	}
	if (cmd == D_F_OFD_GETLK) {
		if (fl.l_type != F_RDLCK && fl.l_type != F_WRLCK &&
		    fl.l_type != F_UNLCK) {
			error = EINVAL;
			goto out;
		}
		error = VOP_ADVLOCK(vp, (caddr_t)fp, F_GETLK, &fl, F_FLOCK);
		if (error == 0)
			error = darwin_flock_out(&fl, uaddr);
		goto out;
	}
	flags = F_FLOCK | (cmd == D_F_OFD_SETLKW ? F_WAIT : 0);
	switch (fl.l_type) {
	case F_RDLCK:
		if ((fp->f_flag & FREAD) == 0) {
			error = EBADF;
			break;
		}
		atomic_set_int(&fp->f_flag, FHASLOCK);
		error = VOP_ADVLOCK(vp, (caddr_t)fp, F_SETLK, &fl, flags);
		break;
	case F_WRLCK:
		if ((fp->f_flag & FWRITE) == 0) {
			error = EBADF;
			break;
		}
		atomic_set_int(&fp->f_flag, FHASLOCK);
		error = VOP_ADVLOCK(vp, (caddr_t)fp, F_SETLK, &fl, flags);
		break;
	case F_UNLCK:
		error = VOP_ADVLOCK(vp, (caddr_t)fp, F_UNLCK, &fl, F_FLOCK);
		break;
	default:
		error = EINVAL;
		break;
	}
out:
	fdrop(fp, td);
	return (error);
}

static int
darwin_ofd_lock(struct thread *td, int fd, int cmd, void *uaddr)
{
	struct flock fl;
	int error;

	if ((error = darwin_flock_in(uaddr, &fl)) != 0)
		return (error);
	return (darwin_ofd_do(td, fd, cmd, fl, uaddr));
}

/*
 * F_SETLKWTIMEOUT (10) and F_OFD_SETLKWTIMEOUT (93): F_SETLKW and
 * F_OFD_SETLKW, giving up with ETIMEDOUT after the relative timeout in
 * struct flocktimeout { struct flock fl; struct timespec timeout; }.
 * FreeBSD's lock wait has no timeout, so the lock is tried every 10 ms
 * until it is granted, the time is up, or a signal comes (EINTR).  Apple's
 * SQLite waits for its OFD locks this way.
 */
struct darwin_flocktimeout {
	struct darwin_flock	fl;
	int64_t			tv_sec;
	long			tv_nsec;
};
CTASSERT(sizeof(struct darwin_flocktimeout) == 40);

static int
darwin_lock_timeout(struct thread *td, int fd, bool ofd, void *uaddr)
{
	struct darwin_flocktimeout ft;
	struct flock fl, try;
	sbintime_t deadline;
	int error;

	if ((error = copyin(uaddr, &ft, sizeof(ft))) != 0)
		return (error);
	if (ft.tv_sec < 0 || ft.tv_nsec < 0 || ft.tv_nsec >= 1000000000)
		return (EINVAL);
	if ((error = darwin_flock_in(uaddr, &fl)) != 0)
		return (error);
	/* more than 2^30 s would not fit in the deadline: 34 years will do */
	deadline = sbinuptime() + tstosbt((struct timespec){
	    MIN(ft.tv_sec, 1LL << 30), ft.tv_nsec });
	for (;;) {
		try = fl;
		error = ofd ? darwin_ofd_do(td, fd, D_F_OFD_SETLK, try, NULL) :
		    kern_fcntl(td, fd, F_SETLK, (intptr_t)&try);
		if (error != EAGAIN)
			return (error);
		if (sbinuptime() >= deadline)
			return (ETIMEDOUT);
		error = pause_sig("dlockto", MAX(1, hz / 100));
		if (error != 0 && error != EWOULDBLOCK)
			return (EINTR);
	}
}

static int
darwin_getpath(struct thread *td, int fd, void *ubuf)
{
	struct file *fp;
	char *path, *freepath, *firm;
	int error;

	error = getvnode(td, fd, &cap_fcntl_rights, &fp);
	if (error != 0)
		return (error);
	error = vn_fullpath(fp->f_vnode, &path, &freepath);
	fdrop(fp, td);
	if (error != 0)
		return (error);
	/* Darwin's buffer is MAXPATHLEN (1024) bytes; paths as Darwin sees them. */
	path = __DECONST(char *, darwin_path_view(path));
	if ((firm = darwin_firmlink_path(td, path)) != NULL)
		path = firm;
	if (strlen(path) + 1 > MAXPATHLEN)
		error = ENAMETOOLONG;
	else
		error = copyout(path, ubuf, strlen(path) + 1);
	free(firm, M_TEMP);
	free(freepath, M_TEMP);
	return (error);
}

/*
 * Data protection classes (F_GETPROTECTIONCLASS, F_SETPROTECTIONCLASS).
 * A Mac with Apple silicon has content protection on its Data volume, so a
 * class set on a file or directory is kept and read back; nothing is
 * encrypted by it here (there is no keybag).  The class is a one-byte
 * system-namespace attribute, which Darwin's listxattr does not show
 * (user namespace only), written as the kernel: a jail's root may not
 * write that namespace itself, so write access to the vnode is checked
 * instead.  xnu's classes: 0 a directory without one (DIR_NONE), 1-6 A-F,
 * 7 CX; a file takes 1-7.  Without one, a directory reads 0 and a file 4,
 * D, "no protection" (my choice: what it is here).  installcoordinationd
 * aborted at the ENOTSUP of a volume without protection.
 */
#define	D_PROTCLASS_ATTR	"darwin.protectionclass"
#define	D_PROTCLASS_DIR_NONE	0
#define	D_PROTCLASS_D		4
#define	D_PROTCLASS_MAX		7

static int
darwin_protclass(struct thread *td, int fd, bool set, int class)
{
	struct file *fp;
	struct vnode *vp;
	char c;
	int error, len;

	error = getvnode(td, fd, &cap_fcntl_rights, &fp);
	if (error != 0)
		return (error);
	vp = fp->f_vnode;
	if (vp->v_type != VREG && vp->v_type != VDIR) {
		error = EINVAL;
		goto out;
	}
	if (set) {
		if (class < (vp->v_type == VDIR ? D_PROTCLASS_DIR_NONE : 1) ||
		    class > D_PROTCLASS_MAX) {
			error = EINVAL;
			goto out;
		}
		vn_lock(vp, LK_SHARED | LK_RETRY);
		error = VOP_ACCESS(vp, VWRITE, td->td_ucred, td);
		VOP_UNLOCK(vp);
		if (error != 0)
			goto out;
		c = (char)class;
		error = vn_extattr_set(vp, 0, EXTATTR_NAMESPACE_SYSTEM,
		    D_PROTCLASS_ATTR, 1, &c, td);
		goto out;
	}
	len = 1;
	if (vn_extattr_get(vp, 0, EXTATTR_NAMESPACE_SYSTEM, D_PROTCLASS_ATTR,
	    &len, &c, td) == 0 && len == 1)
		td->td_retval[0] = (unsigned char)c;
	else
		td->td_retval[0] = vp->v_type == VDIR ? D_PROTCLASS_DIR_NONE :
		    D_PROTCLASS_D;
out:
	fdrop(fp, td);
	return (error);
}

/* fcntl(fd, cmd, arg), fcntl_nocancel */
int
darwin_fcntl(struct thread *td, void *argp)
{
	register_t *a = argp;
	int fd = (int)a[0], cmd = (int)a[1];
	intptr_t arg = (intptr_t)a[2];
	int error;

	switch (cmd) {
	case D_F_DUPFD:
		return (kern_fcntl(td, fd, F_DUPFD, arg));
	case D_F_DUPFD_CLOEXEC:
		return (kern_fcntl(td, fd, F_DUPFD_CLOEXEC, arg));
	case D_F_GETFD:
		/* Darwin's FD_CLOFORK (fcntl_private.h) is 2, FreeBSD's 4 */
		error = kern_fcntl(td, fd, F_GETFD, arg);
		if (error == 0)
			td->td_retval[0] =
			    (td->td_retval[0] & FD_CLOEXEC ? D_FD_CLOEXEC : 0) |
			    (td->td_retval[0] & FD_CLOFORK ? D_FD_CLOFORK : 0);
		return (error);
	case D_F_SETFD:
		return (kern_fcntl(td, fd, F_SETFD,
		    (arg & D_FD_CLOEXEC ? FD_CLOEXEC : 0) |
		    (arg & D_FD_CLOFORK ? FD_CLOFORK : 0)));
	case D_F_GETFL:
		error = kern_fcntl(td, fd, F_GETFL, arg);
		if (error == 0)
			td->td_retval[0] = darwin_oflags_out(td->td_retval[0]);
		return (error);
	case D_F_SETFL:
		return (kern_fcntl(td, fd, F_SETFL, darwin_oflags((int)arg)));
	case D_F_GETOWN:
		return (kern_fcntl(td, fd, F_GETOWN, arg));
	case D_F_SETOWN:
		return (kern_fcntl(td, fd, F_SETOWN, arg));
	case D_F_GETLK:
		return (darwin_posix_lock(td, fd, F_GETLK, (void *)arg));
	case D_F_SETLK:
		return (darwin_posix_lock(td, fd, F_SETLK, (void *)arg));
	case D_F_SETLKW:
		return (darwin_posix_lock(td, fd, F_SETLKW, (void *)arg));
	case D_F_OFD_SETLK:
	case D_F_OFD_SETLKW:
	case D_F_OFD_GETLK:
		return (darwin_ofd_lock(td, fd, cmd, (void *)arg));
	case D_F_SETLKWTIMEOUT:
		return (darwin_lock_timeout(td, fd, false, (void *)arg));
	case D_F_OFD_SETLKWTIMEOUT:
		return (darwin_lock_timeout(td, fd, true, (void *)arg));
	case D_F_GETPATH:
	case D_F_GETPATH_NOFIRMLINK:
		return (darwin_getpath(td, fd, (void *)arg));
	case D_F_FULLFSYNC:
	case D_F_BARRIERFSYNC:
		return (kern_fsync(td, fd, true));
	/* Hints, and code signature registration: nothing to do here. */
	case D_F_FLUSH_DATA:
	case D_F_PREALLOCATE:
	case D_F_RDADVISE:
	case D_F_RDAHEAD:
	case D_F_NOCACHE:
	case D_F_SPECULATIVE_READ:
	case D_F_SETNOSIGPIPE:
	case D_F_ADDSIGS:
	case D_F_ADDFILESIGS:
	case D_F_CHECK_LV:
		td->td_retval[0] = 0;
		return (0);
	case D_F_GETNOSIGPIPE:
		td->td_retval[0] = 0;
		return (0);
	case D_F_GETPROTECTIONCLASS:
	case D_F_SETPROTECTIONCLASS:
		/* (darwin_protclass; containermanagerd sets them on its
		 * directories too) */
		return (darwin_protclass(td, fd,
		    cmd == D_F_SETPROTECTIONCLASS, (int)arg));
	case D_F_ADDFILESIGS_RETURN: {
		/*
		 * The argument is a fsignatures_t whose first member,
		 * fs_file_start (an off_t), xnu overwrites with the end of the
		 * signed range (the blob's csb_end_offset, a file offset).
		 * Signatures are not checked here: say the whole file is
		 * covered. Current dyld refuses a shared cache, or a dylib,
		 * whose signed range stops short of its code signature.
		 */
		struct stat sb;
		off_t end;

		error = kern_fstat(td, fd, &sb);
		if (error != 0)
			return (error);
		end = sb.st_size;
		return (copyout(&end, (void *)arg, sizeof(end)));
	}
	default:
		DARWIN_DPRINTF("pid %d: fcntl cmd %d not supported\n",
		    td->td_proc->p_pid, cmd);
		return (EINVAL);
	}
}

/* ---- time and limits ---- */

/* A Darwin timeval from user space; the padding word is ignored. */
int
darwin_timeval_in(const void *uaddr, struct timeval *tv)
{
	struct darwin_timeval dtv;
	int error;

	error = copyin(uaddr, &dtv, sizeof(dtv));
	if (error != 0)
		return (error);
	tv->tv_sec = dtv.tv_sec;
	tv->tv_usec = dtv.tv_usec;
	return (0);
}

void
darwin_timeval_out(const struct timeval *tv, struct darwin_timeval *dtv)
{

	dtv->tv_sec = tv->tv_sec;
	dtv->tv_usec = (int32_t)tv->tv_usec;
	dtv->tv_pad = 0;
}

/*
 * gettimeofday(tp, tzp, mach_absolute_time *): xnu also stores the
 * mach_absolute_time() of the same moment through the third pointer.
 */
int
darwin_gettimeofday(struct thread *td, void *argp)
{
	register_t *a = argp;
	struct timeval tv;
	struct timezone tz = { 0, 0 };
	uint64_t abs;
	int error = 0;

	abs = mach_abstime_now();
	microtime(&tv);
	if (a[0] != 0)
		error = copyout(&tv, (void *)a[0], sizeof(tv));
	if (error == 0 && a[1] != 0)
		error = copyout(&tz, (void *)a[1], sizeof(tz));
	if (error == 0 && a[2] != 0)
		error = copyout(&abs, (void *)a[2], sizeof(abs));
	td->td_retval[0] = 0;
	return (error);
}

#define	D_RLIMIT_AS		5
#define	D_RLIMIT_NOFILE		8
#define	D_RLIM_NLIMITS		9
#define	D_RLIMIT_POSIX_FLAG	0x1000

/* Darwin resource numbers: 0-4 and 6-8 are FreeBSD's; 5 is RLIMIT_AS. */
static int
darwin_rlimit_which(int which, u_int *out)
{

	which &= ~D_RLIMIT_POSIX_FLAG;
	if (which < 0 || which >= D_RLIM_NLIMITS)
		return (EINVAL);
	*out = which == D_RLIMIT_AS ? RLIMIT_AS : which;
	return (0);
}

/* getrlimit(resource, rlp) */
int
darwin_getrlimit(struct thread *td, void *argp)
{
	register_t *a = argp;
	struct rlimit rl;
	u_int which;
	int error;

	if ((error = darwin_rlimit_which((int)a[0], &which)) != 0)
		return (error);
	lim_rlimit(td, which, &rl);
	return (copyout(&rl, (void *)a[1], sizeof(rl)));
}

/* setrlimit(resource, rlp) */
int
darwin_setrlimit(struct thread *td, void *argp)
{
	register_t *a = argp;
	struct rlimit rl;
	u_int which;
	int error;

	if ((error = darwin_rlimit_which((int)a[0], &which)) != 0)
		return (error);
	if ((error = copyin((void *)a[1], &rl, sizeof(rl))) != 0)
		return (error);
	return (kern_setrlimit(td, which, &rl));
}

/* ---- startup calls ---- */

/* pipe() (42): as xnu, the two descriptors come back in x0 and x1. */
int
darwin_pipe(struct thread *td, void *argp __unused)
{
	int fildes[2], error;

	if ((error = kern_pipe(td, fildes, 0, NULL, NULL)) != 0)
		return (error);
	td->td_retval[0] = fildes[0];
	td->td_retval[1] = fildes[1];
	return (0);
}

/* getentropy(buf, size): at most 256 bytes, all or nothing. */
int
darwin_getentropy(struct thread *td, void *argp)
{
	register_t *a = argp;
	char buf[256];
	size_t len = (size_t)a[1];

	if (len > sizeof(buf))
		return (EINVAL);
	arc4random_buf(buf, len);
	return (copyout(buf, (void *)a[0], len));
}

/*
 * gethostuuid(uuid_buf, timeoutp): xnu-7195 sys_generic.c copies the
 * timeout in, then gives IOKit's platform UUID (IOPlatformUUID), in
 * uuid_t's byte order, big-endian as its string form. In a jail (macOS) it
 * is that: the Mac's own (darwin_adt.c); a jail's hostuuid is all zeros, and
 * macOS named its keychain folder and ByHost preferences for it. Outside one
 * (Darling) it stays FreeBSD's per-install kern.hostuuid, which the keychain
 * folders there are named for. It is always available, so the timeout is
 * only checked.
 */
int
darwin_gethostuuid(struct thread *td, void *argp)
{
	register_t *a = argp;
	struct timespec ts;
	char str[HOSTUUIDLEN];
	struct uuid uuid;
	uint8_t buf[16];
	int error;

	if ((error = copyin((void *)a[1], &ts, sizeof(ts))) != 0)
		return (error);
	if (jailed(td->td_ucred) && darwin_platform_uuid(buf))
		return (copyout(buf, (void *)a[0], sizeof(buf)));
	getcredhostuuid(td->td_ucred, str, sizeof(str));
	if (parse_uuid(str, &uuid) != 0)
		return (EINVAL);
	be_uuid_enc(buf, &uuid);
	return (copyout(buf, (void *)a[0], sizeof(buf)));
}

/*
 * POSIX shared memory names, as xnu-7195 posix_shm.c pshm_get_name: at
 * most PSHMNAMLEN (31) characters (ENAMETOOLONG) and at least one (EINVAL).
 */
#define	D_PSHMNAMLEN	31

/*
 * FreeBSD's name for a Darwin one: FreeBSD's names must start with '/',
 * Darwin's needn't (notifyd's is "apple.shm.notification_center"), so a
 * name without one gets one (my choice: Darwin's "x" and "/x" are then the
 * same object). FreeBSD copies the name in from user space, so the new name
 * goes in a page mapped for the call; *upathp is the name to pass, and
 * *mapped that page (0 if the caller's own name is used), for
 * darwin_shm_done().
 */
static int
darwin_shm_name(struct thread *td, const char *uname, const char **upathp,
    vm_offset_t *mapped)
{
	char name[D_PSHMNAMLEN + 2];
	struct mmap_req mr;
	size_t len;
	int error;

	*upathp = uname;
	*mapped = 0;
	error = copyinstr(uname, name + 1, D_PSHMNAMLEN + 1, &len);
	if (error != 0)
		return (error);
	if (len < 2)
		return (EINVAL);
	if (name[1] == '/')
		return (0);
	name[0] = '/';
	memset(&mr, 0, sizeof(mr));
	mr.mr_len = PAGE_SIZE;
	mr.mr_prot = PROT_READ | PROT_WRITE;
	mr.mr_flags = MAP_ANON | MAP_PRIVATE;
	mr.mr_fd = -1;
	if ((error = kern_mmap(td, &mr)) != 0)
		return (error);
	*mapped = (vm_offset_t)td->td_retval[0];
	if ((error = copyout(name, (void *)*mapped, len + 1)) != 0) {
		(void)kern_munmap(td, *mapped, PAGE_SIZE);
		*mapped = 0;
		return (error);
	}
	*upathp = (const char *)*mapped;
	return (0);
}

static void
darwin_shm_done(struct thread *td, vm_offset_t mapped)
{
	register_t r;

	if (mapped == 0)
		return;
	r = td->td_retval[0];
	(void)kern_munmap(td, mapped, PAGE_SIZE);
	td->td_retval[0] = r;
}

/*
 * shm_open(name, oflag, mode): FreeBSD's POSIX shared memory objects,
 * close-on-exec as xnu's. xnu ignores open flags other than the access
 * mode, O_CREAT, O_EXCL and O_TRUNC, so the rest are dropped here (FreeBSD
 * refuses them). My choices: a name without a leading '/' gets one
 * (darwin_shm_name()); O_WRONLY opens O_RDWR, as FreeBSD has no write-only
 * object.
 */
int
darwin_shm_open(struct thread *td, void *argp)
{
	register_t *a = argp;
	const char *upath;
	vm_offset_t mapped;
	int error, flags;

	error = darwin_shm_name(td, (const char *)a[0], &upath, &mapped);
	if (error != 0)
		return (error);
	flags = darwin_oflags((int)a[1]);
	if ((flags & O_ACCMODE) == O_WRONLY)
		flags = (flags & ~O_ACCMODE) | O_RDWR;
	flags &= O_ACCMODE | O_CREAT | O_EXCL | O_TRUNC;
	error = kern_shm_open(td, upath, flags | O_CLOEXEC,
	    (mode_t)a[2] & ALLPERMS, NULL);
	darwin_shm_done(td, mapped);
	return (error);
}

/* shm_unlink(name) */
int
darwin_shm_unlink(struct thread *td, void *argp)
{
	register_t *a = argp;
	struct shm_unlink_args ua;
	vm_offset_t mapped;
	int error;

	error = darwin_shm_name(td, (const char *)a[0], &ua.path, &mapped);
	if (error != 0)
		return (error);
	error = sys_shm_unlink(td, &ua);
	td->td_retval[0] = 0;	/* not the page's address (kern_mmap) */
	darwin_shm_done(td, mapped);
	return (error);
}

/*
 * csrctl(op, buffer, size) (483): System Integrity Protection's
 * configuration, as xnu's kern_csr.c: CHECK (0) answers 0 when every bit
 * of the mask is allowed, else EPERM; GET_ACTIVE_CONFIG (1) gives the
 * bits.  darwin.ko enforces no SIP; the bits it reports are
 * compat.darwin.csr_config, by default CSR_ALLOW_UNRESTRICTED_FS (0x2),
 * which is true here: nothing protects the system volume.  Apple's launchd
 * reads that bit (csr_check(2) at start) and honours `launchctl disable`
 * for Apple's own jobs only when it is allowed; the rc script's minimal
 * session needs that.  Answering EPERM to everything had launchd start
 * all of them.
 */
#define	D_CSR_SYSCALL_CHECK		0
#define	D_CSR_SYSCALL_GET_ACTIVE_CONFIG	1
#define	D_CSR_ALLOW_UNRESTRICTED_FS	0x0002

SYSCTL_DECL(_compat_darwin);
static u_int darwin_csr_config = D_CSR_ALLOW_UNRESTRICTED_FS;
SYSCTL_UINT(_compat_darwin, OID_AUTO, csr_config, CTLFLAG_RW,
    &darwin_csr_config, 0,
    "System Integrity Protection bits csrctl reports as allowed");

int
darwin_csrctl(struct thread *td __unused, void *argp)
{
	register_t *a = argp;
	uint32_t op = (uint32_t)a[0], mask, config = darwin_csr_config;
	int error;

	if (op > D_CSR_SYSCALL_GET_ACTIVE_CONFIG)
		return (ENOSYS);
	if (a[1] == 0 || (size_t)a[2] != sizeof(mask))
		return (EINVAL);
	switch (op) {
	case D_CSR_SYSCALL_CHECK:
		if ((error = copyin((void *)a[1], &mask, sizeof(mask))) != 0)
			return (error);
		return ((config & mask) == mask ? 0 : EPERM);
	case D_CSR_SYSCALL_GET_ACTIVE_CONFIG:
		return (copyout(&config, (void *)a[1], sizeof(config)));
	default:
		return (ENOSYS);
	}
}

/* SDK sys/attr.h, sys/ioccom.h (the same as FreeBSD's IOCPARM_*) */
#define	D_FSOPT_NOFOLLOW	0x00000001
#define	D_IOCPARM_MAX		(IOCPARM_MASK + 1)

/*
 * File system controls on vp (xnu vfs_syscalls.c fsctl_internal): devices
 * have none (ENOTTY); a size over IOCPARM_MAX is EINVAL; an IOC_IN
 * request's data must be readable.  Then the file system answers, and none
 * here has a Darwin control (APFSIOC_*, FSIOC_* and the rest): ENOTTY, as a
 * Mac's volume answers one it doesn't support -- what callers check for
 * (dyld's libignition takes ENOTTY from fsctl("/", APFSIOC_...) as "not
 * APFS" and goes on; ENOSYS stopped Apple's launchd).
 *
 * One is answered: 0xc0104a66, _IOWR('J', 0x66, 16), the graft records of
 * a volume (cryptexd asks /System/Volumes/Preboot for their number, the
 * 16 bytes zeroed, and logs "get graft info num records"; with ENOTTY it
 * aborts, "Failed to copy grafted system cryptexes").  Nothing is grafted
 * here (the system cryptexes are plain directories on Preboot), so the
 * answer is the zeroed record: none.
 */
#define	D_APFSIOC_GRAFT_INFO	0xc0104a66UL

static int
darwin_fsctl_vp(struct vnode *vp, u_long cmd, void *udata)
{
	char *buf;
	size_t size = IOCPARM_LEN(cmd);
	int error;

	if (vp->v_type == VCHR || vp->v_type == VBLK)
		return (ENOTTY);
	if (size > D_IOCPARM_MAX)
		return (EINVAL);
	if ((cmd & IOC_IN) != 0 && size > 0) {
		buf = malloc(size, M_TEMP, M_WAITOK);
		error = copyin(udata, buf, size);
		free(buf, M_TEMP);
		if (error != 0)
			return (error);
	}
	if (cmd == D_APFSIOC_GRAFT_INFO) {
		char none[IOCPARM_LEN(D_APFSIOC_GRAFT_INFO)] = { 0 };

		return (copyout(none, udata, sizeof(none)));
	}
	return (ENOTTY);
}

/* fsctl(path, request, data, options) (242) */
int
darwin_fsctl(struct thread *td, void *argp)
{
	register_t *a = argp;
	struct nameidata nd;
	int error;

	NDINIT(&nd, LOOKUP, ((u_int)a[3] & D_FSOPT_NOFOLLOW ? NOFOLLOW :
	    FOLLOW) | AUDITVNODE1, UIO_USERSPACE, (const char *)a[0]);
	if ((error = namei(&nd)) != 0)
		return (error);
	NDFREE_PNBUF(&nd);
	error = darwin_fsctl_vp(nd.ni_vp, (u_long)a[1], (void *)a[2]);
	vrele(nd.ni_vp);
	return (error);
}

/* ffsctl(fd, request, data, options) (245) */
int
darwin_ffsctl(struct thread *td, void *argp)
{
	register_t *a = argp;
	struct file *fp;
	int error;

	if ((error = getvnode(td, (int)a[0], &cap_no_rights, &fp)) != 0)
		return (error);
	error = darwin_fsctl_vp(fp->f_vnode, (u_long)a[1], (void *)a[2]);
	fdrop(fp, td);
	return (error);
}

/*
 * mremap_encrypted(addr, len, cryptid, cputype, cpusubtype): as xnu, cryptid 0
 * is "not encrypted, just an empty load command" (ld64 adds one to arm64
 * images). FairPlay-encrypted images can't be supported.
 */
int
darwin_mremap_encrypted(struct thread *td __unused, void *argp)
{
	register_t *a = argp;

	if (((vm_offset_t)a[0] & PAGE_MASK) != 0)
		return (EINVAL);
	return ((uint32_t)a[2] == 0 ? 0 : ENOTSUP);
}

/*
 * VFS_VGET(mp, ino), and ZFS's object 2 by name.  FreeBSD's ZFS keeps the
 * numbers 1 and 2 for its .zfs and .zfs/snapshot directories
 * (ZFSCTL_INO_ROOT, _SNAPDIR), and zfs_vget refuses them (EOPNOTSUPP),
 * yet object 2 is a real file too: the first one made in the dataset, in
 * practice a directory of its root (/System in the Apple root, Cryptexes
 * on Preboot).  fsgetpath of it failed, so CoreServices' bookmarks, which
 * walk up a path by its parents' ids, stopped below it: every bookmark
 * under /System lost its first names and its volume, and resolved stale.
 * So when ZFS refuses 2, the root directory's entry with file number 2 is
 * looked up by its name.  mp is busied by the caller; *vpp comes back
 * locked (LK_SHARED).
 */
static int
darwin_vget(struct mount *mp, ino_t ino, struct vnode **vpp)
{
	struct thread *td = curthread;
	struct componentname cn;
	struct vnode *dvp;
	struct vattr va;
	struct dirent *dp;
	char *dirbuf, name[MAXNAMLEN + 1];
	size_t dirbuflen, len;
	off_t off;
	int eofflag, error;

	error = VFS_VGET(mp, ino, LK_SHARED, vpp);
	if (error != EOPNOTSUPP || ino != 2 ||
	    strcmp(mp->mnt_stat.f_fstypename, "zfs") != 0)
		return (error);
	if ((error = VFS_ROOT(mp, LK_SHARED, &dvp)) != 0)
		return (error);
	error = VOP_GETATTR(dvp, &va, td->td_ucred);
	if (error != 0) {
		vput(dvp);
		return (error);
	}
	dirbuflen = MAX(DEV_BSIZE, GENERIC_MAXDIRSIZ);
	if (dirbuflen < va.va_blocksize)
		dirbuflen = va.va_blocksize;
	dirbuf = malloc(dirbuflen, M_TEMP, M_WAITOK);
	name[0] = '\0';
	len = 0;
	off = 0;
	eofflag = 0;
	for (;;) {
		error = vn_dir_next_dirent(dvp, td, dirbuf, dirbuflen, &dp,
		    &len, &off, &eofflag);
		if (error != 0 || len == 0)
			break;
		if (dp->d_fileno == 2 && dp->d_type != DT_WHT &&
		    !(dp->d_namlen == 1 && dp->d_name[0] == '.') &&
		    !(dp->d_namlen == 2 && dp->d_name[0] == '.' &&
		    dp->d_name[1] == '.')) {
			memcpy(name, dp->d_name, dp->d_namlen);
			name[dp->d_namlen] = '\0';
			break;
		}
	}
	free(dirbuf, M_TEMP);
	if (error == 0 && name[0] == '\0')
		error = ENOENT;
	if (error == 0) {
		memset(&cn, 0, sizeof(cn));
		cn.cn_nameiop = LOOKUP;
		cn.cn_flags = ISLASTCN | LOCKLEAF;
		cn.cn_lkflags = LK_SHARED;
		cn.cn_cred = td->td_ucred;
		cn.cn_nameptr = name;
		cn.cn_namelen = strlen(name);
		error = VOP_LOOKUP(dvp, vpp, &cn);
	}
	vput(dvp);
	return (error);
}

/*
 * fsgetpath(buf, bufsize, fsid, objid), xnu vfs_syscalls.c
 * fsgetpath_extended/fsgetpath_internal: the volume whose fsid.val[0]
 * matches (Darwin's st_dev, here too: stat64 gives va_fsid, which is the
 * mount's f_fsid.val[0]), the object VFS_VGET(objid); the path as the
 * caller sees it (darwin_path_view); the length returned counts the NUL;
 * bufsize at most PAGE_SIZE; an unknown volume is ENOTSUP. xnu has a
 * caller who isn't root pass an access check on the way to the object
 * (BUILDPATH_CHECKACCESS); here the path is looked up again with the
 * caller's credentials and must reach the same vnode (my equivalent).
 */
int
darwin_fsgetpath(struct thread *td, void *argp)
{
	register_t *a = argp;
	size_t bufsize = (size_t)a[1];
	uint64_t objid = (uint64_t)a[3];
	struct nameidata nd;
	struct mount *mp;
	struct vnode *vp;
	char *path, *freepath;
	const char *view;
	int32_t fsid[2];
	size_t len;
	int error;

	if (bufsize == 0 || bufsize > PAGE_SIZE)
		return (EINVAL);
	if ((error = copyin((void *)a[2], fsid, sizeof(fsid))) != 0)
		return (error);
	mtx_lock(&mountlist_mtx);
	TAILQ_FOREACH(mp, &mountlist, mnt_list)
		if (DARWIN_DEV(mp->mnt_stat.f_fsid.val[0]) ==
		    DARWIN_DEV(fsid[0]))
			break;
	if (mp == NULL) {
		mtx_unlock(&mountlist_mtx);
		return (ENOTSUP);
	}
	/* drops mountlist_mtx */
	if (vfs_busy(mp, MBF_MNTLSTLOCK) != 0)
		return (ENOTSUP);
	error = darwin_vget(mp, (ino_t)darwin_fileid(mp, objid), &vp);
	vfs_unbusy(mp);
	if (error != 0)
		return (error == EINVAL ? ENOENT : error);
	VOP_UNLOCK(vp);
	error = vn_fullpath(vp, &path, &freepath);
	if (error != 0) {
		vrele(vp);
		return (error);
	}
	if (td->td_ucred->cr_uid != 0) {
		NDINIT(&nd, LOOKUP, NOFOLLOW, UIO_SYSSPACE, path);
		error = namei(&nd);
		if (error == 0) {
			if (nd.ni_vp != vp)
				error = ENOENT;
			NDFREE_PNBUF(&nd);
			vrele(nd.ni_vp);
		}
	}
	vrele(vp);
	if (error == 0) {
		char *firm;

		view = darwin_path_view(path);
		if ((firm = darwin_firmlink_path(td, view)) != NULL)
			view = firm;
		len = strlen(view) + 1;
		if (len > bufsize)
			error = ENOSPC;
		else
			error = copyout(view, (void *)a[0], len);
		if (error == 0)
			td->td_retval[0] = len;
		free(firm, M_TEMP);
	}
	free(freepath, M_TEMP);
	return (error);
}

/* ---- *at calls (xnu syscalls.master 465-475): AT_FDCWD and AT_* differ ---- */

/* faccessat(fd, path, amode, flag) */
int
darwin_faccessat(struct thread *td, void *argp)
{
	register_t *a = argp;

	return (kern_accessat(td, darwin_atfd((int)a[0]), (const char *)a[1],
	    UIO_USERSPACE, darwin_atflags((int)a[3]), (int)a[2]));
}

/* fchmodat(fd, path, mode, flag) */
int
darwin_fchmodat(struct thread *td, void *argp)
{
	register_t *a = argp;

	return (kern_fchmodat(td, darwin_atfd((int)a[0]), (const char *)a[1],
	    UIO_USERSPACE, (mode_t)a[2], darwin_atflags((int)a[3])));
}

/* fchownat(fd, path, uid, gid, flag) */
int
darwin_fchownat(struct thread *td, void *argp)
{
	register_t *a = argp;

	return (kern_fchownat(td, darwin_atfd((int)a[0]), (const char *)a[1],
	    UIO_USERSPACE, (int)a[2], (int)a[3], darwin_atflags((int)a[4])));
}

/* linkat(fd1, path1, fd2, path2, flag) */
int
darwin_linkat(struct thread *td, void *argp)
{
	register_t *a = argp;

	return (kern_linkat(td, darwin_atfd((int)a[0]), darwin_atfd((int)a[2]),
	    (const char *)a[1], (const char *)a[3], UIO_USERSPACE,
	    darwin_atflags((int)a[4])));
}

/*
 * unlinkat(fd, path, flag), xnu vfs_syscalls.c: AT_REMOVEDIR or
 * AT_REMOVEDIR_DATALESS (0x100, what Darwin's rm uses) makes it rmdir; any
 * other flag is EINVAL.
 */
#define	D_AT_REMOVEDIR_DATALESS	0x0100

int
darwin_unlinkat(struct thread *td, void *argp)
{
	register_t *a = argp;
	int fd = darwin_atfd((int)a[0]), flag = (int)a[2];

	if (flag & ~(D_AT_REMOVEDIR | D_AT_REMOVEDIR_DATALESS))
		return (EINVAL);
	if (flag & (D_AT_REMOVEDIR | D_AT_REMOVEDIR_DATALESS))
		return (kern_frmdirat(td, fd, (const char *)a[1], FD_NONE,
		    UIO_USERSPACE, 0));
	return (kern_funlinkat(td, fd, (const char *)a[1], FD_NONE,
	    UIO_USERSPACE, 0, 0));
}

/* readlinkat(fd, path, buf, bufsize) */
int
darwin_readlinkat(struct thread *td, void *argp)
{
	register_t *a = argp;

	return (kern_readlinkat(td, darwin_atfd((int)a[0]), (const char *)a[1],
	    UIO_USERSPACE, (char *)a[2], UIO_USERSPACE, (size_t)a[3]));
}

/* symlinkat(path1, fd, path2) */
int
darwin_symlinkat(struct thread *td, void *argp)
{
	register_t *a = argp;

	return (kern_symlinkat(td, (const char *)a[0], darwin_atfd((int)a[1]),
	    (const char *)a[2], UIO_USERSPACE));
}

/*
 * A path that exists only outside the Darling root (/home) has its parent in
 * it (/compat/darling), so creating it would be tried there: EACCES, or a
 * directory that hides the real one.  To the program it exists; mkdir -p
 * (mkdir of each component, EEXIST being fine) depends on that.
 */
static int
darwin_do_mkdir(struct thread *td, int fd, const char *path, int mode)
{
	struct stat sb;

	if (kern_statat(td, AT_SYMLINK_NOFOLLOW, fd, path, UIO_USERSPACE,
	    &sb) == 0)
		return (EEXIST);
	return (kern_mkdirat(td, fd, path, UIO_USERSPACE, mode));
}

/* mkdir(path, mode) */
int
darwin_mkdir(struct thread *td, void *argp)
{
	register_t *a = argp;

	return (darwin_do_mkdir(td, AT_FDCWD, (const char *)a[0], (int)a[1]));
}

/* mkdirat(fd, path, mode) */
int
darwin_mkdirat(struct thread *td, void *argp)
{
	register_t *a = argp;

	return (darwin_do_mkdir(td, darwin_atfd((int)a[0]),
	    (const char *)a[1], (int)a[2]));
}

/*
 * The path (fd, upath) of a file that may not exist, as a path on the
 * volume its directory is on: for a directory on a firmlink (a nullfs
 * mount of a directory of the Data volume's), that directory's own path on
 * the Data volume, then the last name.  *pathp is a MAXPATHLEN buffer to
 * free (M_TEMP).
 */
static int
darwin_volume_path(struct thread *td, int fd, const char *upath, char **pathp)
{
	struct nameidata nd;
	struct vnode *dvp;
	char *buf, *dir, *freedir, *last;
	size_t len;
	int error;

	buf = malloc(MAXPATHLEN, M_TEMP, M_WAITOK);
	error = copyinstr(upath, buf, MAXPATHLEN, &len);
	if (error != 0)
		goto fail;
	/* the last name, without the slashes after it */
	len--;
	while (len > 1 && buf[len - 1] == '/')
		buf[--len] = '\0';
	if (len == 0) {
		error = ENOENT;
		goto fail;
	}
	last = strrchr(buf, '/');
	if (last == NULL) {
		last = buf;
		NDINIT_AT(&nd, LOOKUP, FOLLOW, UIO_SYSSPACE, ".", fd);
	} else {
		*last++ = '\0';
		NDINIT_AT(&nd, LOOKUP, FOLLOW, UIO_SYSSPACE,
		    buf[0] == '\0' ? "/" : buf, fd);
	}
	if (strcmp(last, ".") == 0 || strcmp(last, "..") == 0 ||
	    last[0] == '\0') {
		error = EINVAL;
		goto fail;
	}
	error = namei(&nd);
	if (error != 0)
		goto fail;
	NDFREE_PNBUF(&nd);
	dvp = nd.ni_vp;
	if (darwin_firmlink(td, dvp->v_mount)) {
		dvp = NULLVPTOLOWERVP(dvp);
		vref(dvp);
		vrele(nd.ni_vp);
	}
	error = vn_fullpath(dvp, &dir, &freedir);
	vrele(dvp);
	if (error != 0)
		goto fail;
	/* last is in buf: the whole path goes together in another */
	*pathp = malloc(MAXPATHLEN, M_TEMP, M_WAITOK);
	len = snprintf(*pathp, MAXPATHLEN, "%s/%s",
	    strcmp(dir, "/") == 0 ? "" : dir, last);
	free(freedir, M_TEMP);
	free(buf, M_TEMP);
	if (len >= MAXPATHLEN) {
		free(*pathp, M_TEMP);
		return (ENAMETOOLONG);
	}
	return (0);
fail:
	free(buf, M_TEMP);
	return (error);
}

/*
 * A rename, as on a Mac's volumes.  The firmlinks (/Users, /private,
 * /Applications ...) and the Data volume are one volume there, and a file
 * moves between them; here each is a mount of its own, and that was EXDEV
 * (errno 18).  Since the firmlinks show as the Data volume (darwin_dev_view),
 * cfprefsd writes a preferences file under /private/var/folders (the
 * volume's temporary directory, by its device) and renames it into
 * ~/Library/Preferences: no preference was saved any more.  So an EXDEV in
 * the Apple root is tried again by the two files' paths on their volumes,
 * which for two firmlinks, or one and the Data volume, is one mount.
 */
static int
darwin_rename1(struct thread *td, int fromfd, const char *from, int tofd,
    const char *to, u_int flags)
{
	char *vfrom, *vto;
	int error;

	error = kern_renameat(td, fromfd, from, tofd, to, UIO_USERSPACE,
	    flags);
	if (error != EXDEV || !darwin_proc_apple(td->td_proc))
		return (error);
	if (darwin_volume_path(td, fromfd, from, &vfrom) != 0)
		return (EXDEV);
	if (darwin_volume_path(td, tofd, to, &vto) != 0) {
		free(vfrom, M_TEMP);
		return (EXDEV);
	}
	error = kern_renameat(td, AT_FDCWD, vfrom, AT_FDCWD, vto,
	    UIO_SYSSPACE, flags);
	free(vfrom, M_TEMP);
	free(vto, M_TEMP);
	return (error);
}

/* rename(from, to) */
int
darwin_rename(struct thread *td, void *argp)
{
	register_t *a = argp;

	return (darwin_rename1(td, AT_FDCWD, (const char *)a[0], AT_FDCWD,
	    (const char *)a[1], 0));
}

/* renameat(fromfd, from, tofd, to) */
int
darwin_renameat(struct thread *td, void *argp)
{
	register_t *a = argp;

	return (darwin_rename1(td, darwin_atfd((int)a[0]), (const char *)a[1],
	    darwin_atfd((int)a[2]), (const char *)a[3], 0));
}

/* renameatx_np's flags (SDK sys/stdio.h) */
#define	D_RENAME_SECLUDE	0x01
#define	D_RENAME_SWAP		0x02
#define	D_RENAME_EXCL		0x04
#define	D_RENAME_NOFOLLOW_ANY	0x10
#define	D_RENAME_RESOLVE_BENEATH 0x20

/*
 * renameatx_np(fromfd, from, tofd, to, flags) (488; renamex_np in libc),
 * xnu vfs_syscalls.c: unknown flags and EXCL with SWAP are EINVAL.
 * RENAME_EXCL is FreeBSD's AT_RENAME_NOREPLACE (EEXIST when `to' exists).
 * RENAME_NOFOLLOW_ANY acts as a plain rename, which follows neither last
 * component (FreeBSD's namei has no "no symlink anywhere"; as getattrlist's
 * FSOPT_NOFOLLOW_ANY).  SWAP and SECLUDE need the file system's support on
 * xnu too, and are ENOTSUP, as there without it; RESOLVE_BENEATH is
 * ENOTSUP (my choice: kern_renameat takes no resolve flags).  dirhelper
 * makes the per-user /var/folders directories this way (NOFOLLOW_ANY), and
 * coreservicesd exited without its cache directory.
 */
int
darwin_renameatx_np(struct thread *td, void *argp)
{
	register_t *a = argp;
	u_int flags = (u_int)a[4];

	if ((flags & ~(D_RENAME_SECLUDE | D_RENAME_SWAP | D_RENAME_EXCL |
	    D_RENAME_NOFOLLOW_ANY | D_RENAME_RESOLVE_BENEATH)) != 0 ||
	    (flags & (D_RENAME_EXCL | D_RENAME_SWAP)) ==
	    (D_RENAME_EXCL | D_RENAME_SWAP))
		return (EINVAL);
	if ((flags & (D_RENAME_SECLUDE | D_RENAME_SWAP |
	    D_RENAME_RESOLVE_BENEATH)) != 0)
		return (ENOTSUP);
	return (darwin_rename1(td, darwin_atfd((int)a[0]), (const char *)a[1],
	    darwin_atfd((int)a[2]), (const char *)a[3],
	    (flags & D_RENAME_EXCL) != 0 ? AT_RENAME_NOREPLACE : 0));
}

/* ---- access_extended (284) ---- */

/* SDK sys/unistd.h */
struct d_accessx_descriptor {
	uint32_t	ad_name_offset;	/* from the buffer's start; 0: as before */
	int32_t		ad_flags;
	int32_t		ad_pad[2];
};
#define	D_ACCESSX_MAX_TABLESIZE	(16 * 1024)
#define	D_READ_OK	(1 << 9)
#define	D_WRITE_OK	(1 << 10)
#define	D_EXECUTE_OK	(1 << 11)
#define	D_APPEND_OK	(1 << 13)
#define	D_RATTR_OK	(1 << 15)
#define	D_WATTR_OK	(1 << 16)
#define	D_REXT_OK	(1 << 17)
#define	D_WEXT_OK	(1 << 18)
#define	D_RPERM_OK	(1 << 19)
#define	D_WPERM_OK	(1 << 20)
#define	D_CHOWN_OK	(1 << 21)

/*
 * access_extended(entries, size, results, uid) (accessx_np in libc), xnu
 * vfs_syscalls.c: several access checks in one call.  The buffer starts
 * with descriptors and ends with their path names; the first name's offset
 * is where the descriptors end.  Each check's errno goes to results[]
 * (ENOENT, EACCES, EPERM and ENOTDIR are results; any other error fails
 * the call, as there).
 *
 * The checks are made as the caller, whatever `uid' says (my choice: xnu
 * builds that user's credential; the callers seen pass their own).  Of
 * the kauth rights only read, write and execute have a FreeBSD access
 * mode: the write-like ones (append, attributes, permissions, owner) are
 * W_OK, the read-like R_OK, and delete rights only need the name to
 * exist.
 *
 * Foundation's -replaceItemAtURL: asks this before it replaces an
 * existing file; without it lsd could never save its database over the
 * previous one, deleted it, and scanned every application again.
 */
int
darwin_access_extended(struct thread *td, void *argp)
{
	register_t *a = argp;
	size_t size = (size_t)a[1];
	struct d_accessx_descriptor *d;
	char *buf;
	int *res;
	const char *name = NULL;
	u_int i, n, off;
	int amode, error, flags;

	if (size < sizeof(*d) + 2 || size > D_ACCESSX_MAX_TABLESIZE)
		return (size > D_ACCESSX_MAX_TABLESIZE ? ENOMEM : EINVAL);
	buf = malloc(size + 1, M_TEMP, M_WAITOK);
	error = copyin((void *)a[0], buf, size);
	if (error != 0) {
		free(buf, M_TEMP);
		return (error);
	}
	buf[size] = '\0';
	d = (struct d_accessx_descriptor *)buf;
	n = (size - 2) / sizeof(*d);
	for (i = 0; i < n; i++) {
		off = d[i].ad_name_offset;
		if (off == 0)
			continue;
		if (off < sizeof(*d) || off >= size) {
			free(buf, M_TEMP);
			return (EINVAL);
		}
		if (off / sizeof(*d) < n)
			n = off / sizeof(*d);
	}
	if (n == 0 || d[0].ad_name_offset == 0) {
		free(buf, M_TEMP);
		return (EINVAL);
	}
	res = malloc(n * sizeof(*res), M_TEMP, M_WAITOK | M_ZERO);
	for (i = 0; i < n && error == 0; i++) {
		if (d[i].ad_name_offset != 0)
			name = buf + d[i].ad_name_offset;
		flags = d[i].ad_flags;
		amode = flags & (R_OK | W_OK | X_OK);
		if ((flags & (D_READ_OK | D_RATTR_OK | D_REXT_OK |
		    D_RPERM_OK)) != 0)
			amode |= R_OK;
		if ((flags & (D_WRITE_OK | D_APPEND_OK | D_WATTR_OK |
		    D_WEXT_OK | D_WPERM_OK | D_CHOWN_OK)) != 0)
			amode |= W_OK;
		if ((flags & D_EXECUTE_OK) != 0)
			amode |= X_OK;
		error = kern_accessat(td, AT_FDCWD, name, UIO_SYSSPACE, 0,
		    amode);
		if (error == ENOENT || error == EACCES || error == EPERM ||
		    error == ENOTDIR) {
			res[i] = error;
			error = 0;
		}
	}
	if (error == 0)
		error = copyout(res, (void *)a[2], n * sizeof(*res));
	free(res, M_TEMP);
	free(buf, M_TEMP);
	return (error);
}

/* ---- pathconf, fpathconf (191, 192) ---- */

/*
 * _PC_* names, Darwin -> FreeBSD (constprobe.sh pathconf): 1-9 are the same,
 * the POSIX names after them moved. Darwin's CASE_SENSITIVE is answered from
 * FreeBSD's _PC_CASE_INSENSITIVE (1 where that isn't supported) and
 * CASE_PRESERVING is 1 (my choice: FreeBSD's filesystems keep case). Other
 * Darwin-only names (NAME_CHARS_MAX, EXTENDED_SECURITY_NP, AUTH_OPAQUE_NP,
 * 2_SYMLINKS, XATTR_SIZE_BITS) get EINVAL and a log line.
 */
#define	D_PC_CASE_SENSITIVE	0x0b
#define	D_PC_CASE_PRESERVING	0x0c

static const struct {
	int	darwin;
	int	freebsd;
} darwin_pc_names[] = {
	{ 0x10, _PC_ALLOC_SIZE_MIN }, { 0x11, _PC_ASYNC_IO },
	{ 0x12, _PC_FILESIZEBITS }, { 0x13, _PC_PRIO_IO },
	{ 0x14, _PC_REC_INCR_XFER_SIZE }, { 0x15, _PC_REC_MAX_XFER_SIZE },
	{ 0x16, _PC_REC_MIN_XFER_SIZE }, { 0x17, _PC_REC_XFER_ALIGN },
	{ 0x18, _PC_SYMLINK_MAX }, { 0x19, _PC_SYNC_IO },
	{ 0x1b, _PC_MIN_HOLE_SIZE },
};

static int
darwin_pathconf_common(struct thread *td, const char *path, int fd, int name)
{
	long value;
	int error, fname, i;

	if (name == D_PC_CASE_PRESERVING) {
		td->td_retval[0] = 1;
		return (0);
	}
	fname = -1;
	if (name >= 1 && name <= 9)
		fname = name;
	else if (name == D_PC_CASE_SENSITIVE)
		fname = _PC_CASE_INSENSITIVE;
	for (i = 0; fname < 0 && i < nitems(darwin_pc_names); i++)
		if (darwin_pc_names[i].darwin == name)
			fname = darwin_pc_names[i].freebsd;
	if (fname < 0) {
		DARWIN_DPRINTF("pid %d: pathconf name %d not translated\n",
		    td->td_proc->p_pid, name);
		return (EINVAL);
	}
	if (path != NULL)
		error = kern_pathconf(td, path, UIO_USERSPACE, fname, FOLLOW,
		    &value);
	else
		error = kern_fpathconf(td, fd, fname, &value);
	if (name == D_PC_CASE_SENSITIVE) {
		if (error == EINVAL) {
			error = 0;
			value = 0;
		}
		value = !value;
	}
	if (error == 0)
		td->td_retval[0] = value;
	return (error);
}

/* pathconf(path, name) */
int
darwin_pathconf(struct thread *td, void *argp)
{
	register_t *a = argp;

	return (darwin_pathconf_common(td, (const char *)a[0], -1, (int)a[1]));
}

/* fpathconf(fd, name) */
int
darwin_fpathconf(struct thread *td, void *argp)
{
	register_t *a = argp;

	return (darwin_pathconf_common(td, NULL, (int)a[0], (int)a[1]));
}

/* ---- calls taking a Darwin struct timeval ---- */

static int
darwin_timeval2_in(const void *uaddr, struct timeval tv[2])
{
	int error;

	error = darwin_timeval_in(uaddr, &tv[0]);
	if (error == 0)
		error = darwin_timeval_in((const struct darwin_timeval *)uaddr +
		    1, &tv[1]);
	return (error);
}

/* utimes(path, times) */
int
darwin_utimes(struct thread *td, void *argp)
{
	register_t *a = argp;
	struct timeval tv[2];
	int error;

	if (a[1] == 0)
		return (kern_utimesat(td, AT_FDCWD, (const char *)a[0],
		    UIO_USERSPACE, NULL, UIO_SYSSPACE));
	if ((error = darwin_timeval2_in((void *)a[1], tv)) != 0)
		return (error);
	return (kern_utimesat(td, AT_FDCWD, (const char *)a[0], UIO_USERSPACE,
	    tv, UIO_SYSSPACE));
}

/* futimes(fd, times) */
int
darwin_futimes(struct thread *td, void *argp)
{
	register_t *a = argp;
	struct timeval tv[2];
	int error;

	if (a[1] == 0)
		return (kern_futimes(td, (int)a[0], NULL, UIO_SYSSPACE));
	if ((error = darwin_timeval2_in((void *)a[1], tv)) != 0)
		return (error);
	return (kern_futimes(td, (int)a[0], tv, UIO_SYSSPACE));
}

/*
 * select(nd, in, ou, ex, tv), select_nocancel. Darwin's fd_set words are
 * 32 bits and xnu copies howmany(nd, 32) of them; kern_select does the same
 * with abi_nfdbits 32 (as for FreeBSD's 32-bit ABI), so a short set
 * allocated for nd descriptors is never read or written past its end.
 */
int
darwin_select(struct thread *td, void *argp)
{
	register_t *a = argp;
	struct timeval tv, *tvp;
	int error;

	tvp = NULL;
	if (a[4] != 0) {
		if ((error = darwin_timeval_in((void *)a[4], &tv)) != 0)
			return (error);
		tvp = &tv;
	}
	return (kern_select(td, (int)a[0], (fd_set *)a[1], (fd_set *)a[2],
	    (fd_set *)a[3], tvp, 32));
}

/*
 * pselect(nd, in, ou, ex, ts, mask), pselect_nocancel (394, 395). The
 * timespec has FreeBSD's arm64 layout; xnu's timespec_is_valid() bounds are
 * EINVAL (tv_sec 0..INT32_MAX, tv_nsec 0..NSEC_PER_SEC inclusive). The mask
 * is Darwin's 32-bit sigset_t (signals 1-31 share numbers); kern_pselect
 * leaves SIGKILL/SIGSTOP unmasked, as xnu's sigcantmask.
 */
int
darwin_pselect(struct thread *td, void *argp)
{
	register_t *a = argp;
	struct timespec ts;
	struct timeval tv, *tvp;
	sigset_t set, *setp;
	uint32_t dset;
	int error;

	tvp = NULL;
	if (a[4] != 0) {
		if ((error = copyin((void *)a[4], &ts, sizeof(ts))) != 0)
			return (error);
		if (ts.tv_sec < 0 || ts.tv_sec > INT32_MAX || ts.tv_nsec < 0 ||
		    ts.tv_nsec > 1000000000)
			return (EINVAL);
		TIMESPEC_TO_TIMEVAL(&tv, &ts);
		tvp = &tv;
	}
	setp = NULL;
	if (a[5] != 0) {
		if ((error = copyin((void *)a[5], &dset, sizeof(dset))) != 0)
			return (error);
		SIGEMPTYSET(set);
		set.__bits[0] = dset;
		setp = &set;
	}
	return (kern_pselect(td, (int)a[0], (fd_set *)a[1], (fd_set *)a[2],
	    (fd_set *)a[3], tvp, setp, 32));
}

/* ---- statfs64, fstatfs64, getfsstat64 (345-347) ---- */

/* SDK sys/mount.h __DARWIN_STRUCT_STATFS64 (2168 bytes, checked by abiprobe) */
struct darwin_statfs64 {
	uint32_t	f_bsize;
	int32_t		f_iosize;
	uint64_t	f_blocks;
	uint64_t	f_bfree;
	uint64_t	f_bavail;
	uint64_t	f_files;
	uint64_t	f_ffree;
	int32_t		f_fsid[2];
	uint32_t	f_owner;
	uint32_t	f_type;
	uint32_t	f_flags;
	uint32_t	f_fssubtype;
	char		f_fstypename[16];	/* MFSTYPENAMELEN */
	char		f_mntonname[1024];	/* MAXPATHLEN */
	char		f_mntfromname[1024];
	uint32_t	f_flags_ext;
	uint32_t	f_reserved[7];
};
CTASSERT(sizeof(struct darwin_statfs64) == 2168);
CTASSERT(offsetof(struct darwin_statfs64, f_mntfromname) == 1112);

/* Darwin MNT_* bits that differ from FreeBSD's (SDK sys/mount.h) */
#define	D_MNT_DONTBROWSE	0x00100000
#define	D_MNT_AUTOMOUNTED	0x00400000
#define	D_MNT_JOURNALED		0x00800000

/*
 * Mount flags: the bits with the same name and value on both are kept;
 * AUTOMOUNTED moves; FreeBSD's journaling (SU+J, gjournal) reads as
 * Darwin's JOURNALED (my choice). Every other bit has a different meaning
 * on Darwin at the same position (MNT_NFS4ACLS is Darwin's NODEV, SUIDDIR
 * its DONTBROWSE, ...) and is dropped. FreeBSD has no MNT_NODEV, so it is
 * never set (my choice, not inferred).
 */
uint32_t
darwin_mntflags(uint64_t f)
{
	uint32_t r;

	r = f & (MNT_RDONLY | MNT_SYNCHRONOUS | MNT_NOEXEC | MNT_NOSUID |
	    MNT_UNION | MNT_ASYNC | MNT_EXPORTED | MNT_LOCAL | MNT_QUOTA |
	    MNT_ROOTFS | MNT_MULTILABEL | MNT_NOATIME);
	if (f & MNT_AUTOMOUNTED)
		r |= D_MNT_AUTOMOUNTED;
	if (f & (MNT_SUJ | MNT_GJOURNAL))
		r |= D_MNT_JOURNALED;
	return (r);
}

/*
 * The Apple root's own volumes (darwin_apfs.c) have the flags a Mac
 * mounts them with.
 *
 * The System volume, at the jail's /, is the Mac's root file system
 * (MNT_ROOTFS), though its dataset is not the host's: fseventsd keeps its
 * global log on the volume that says so, and with none it never starts
 * (every FSEvents client then waits on it: syspolicyd, so authd, so
 * loginwindow).
 *
 * The volumes below /System/Volumes (Data, Preboot, VM, Update, xarts,
 * iSCPreboot, Hardware) are mounted nobrowse there (MNT_DONTBROWSE):
 * without it the Finder listed each among its sidebar's Locations.
 */
uint32_t
darwin_mntflags_apple(uint32_t flags, const char *mntonname)
{
	static const char volumes[] = "/System/Volumes/";

	if (strcmp(mntonname, "/") == 0)
		flags |= MNT_ROOTFS;
	else if (strncmp(mntonname, volumes, sizeof(volumes) - 1) == 0)
		flags |= D_MNT_DONTBROWSE;
	return (flags);
}

static void
darwin_statfs_conv(const struct statfs *sf, struct darwin_statfs64 *ds)
{
	const char *dev;

	memset(ds, 0, sizeof(*ds));
	ds->f_bsize = MIN(sf->f_bsize, UINT32_MAX);
	ds->f_iosize = MIN(sf->f_iosize, INT32_MAX);
	ds->f_blocks = sf->f_blocks;
	ds->f_bfree = sf->f_bfree;
	/* FreeBSD's can go negative into the root reserve; Darwin's can't. */
	ds->f_bavail = sf->f_bavail < 0 ? 0 : sf->f_bavail;
	ds->f_files = sf->f_files;
	ds->f_ffree = sf->f_ffree < 0 ? 0 : sf->f_ffree;
	ds->f_fsid[0] = DARWIN_DEV(sf->f_fsid.val[0]);
	ds->f_fsid[1] = sf->f_fsid.val[1];
	ds->f_owner = sf->f_owner;
	/* FreeBSD's type number and name (ufs, zfs, ...), not Apple's (my choice). */
	ds->f_type = sf->f_type;
	ds->f_flags = darwin_mntflags(sf->f_flags);
	strlcpy(ds->f_fstypename, sf->f_fstypename, sizeof(ds->f_fstypename));
	strlcpy(ds->f_mntonname, darwin_path_view(sf->f_mntonname),
	    sizeof(ds->f_mntonname));
	strlcpy(ds->f_mntfromname, sf->f_mntfromname,
	    sizeof(ds->f_mntfromname));
	/*
	 * APFS, as Apple's code expects of a Mac: a volume of darwin.ko's
	 * disks (mounted as a tmpfs, from its device), and the Apple root's
	 * own (darwin_apfs.c: the System volume, the Data firmlinks).
	 */
	if (darwin_mount_is_disk(sf))
		strlcpy(ds->f_fstypename, "apfs", sizeof(ds->f_fstypename));
	else if ((dev = darwin_apfs_sys_device(curthread, sf)) != NULL) {
		strlcpy(ds->f_fstypename, "apfs", sizeof(ds->f_fstypename));
		strlcpy(ds->f_mntfromname, dev, sizeof(ds->f_mntfromname));
		ds->f_flags = darwin_mntflags_apple(ds->f_flags,
		    ds->f_mntonname);
	}
}

/*
 * A mount's fsid, as Darwin shows it.  FreeBSD clears f_fsid for a jail
 * with enforce_statfs 2, the default (prison_enforce_statfs()), yet stat
 * still gives its first word as st_dev, and darwin.ko's getattrlist gives
 * DEVID and FSID from the mount.  Darwin shows f_fsid to every process, and
 * its programs match it against those: in the Apple jail, CarbonCore made a
 * volume under its real id, looked it up under f_fsid[0], 0, and prepared
 * it again without end (init_featureflags grew by ~800 MB/s).  A cleared
 * fsid is filled in from the mount; the helpers below find the mount.
 */
static bool
darwin_fsid_hidden(const struct statfs *sf)
{

	return (sf->f_fsid.val[0] == 0 && sf->f_fsid.val[1] == 0);
}

/* sf came from the mount vp is on. */
static void
darwin_fsid_vnode(struct statfs *sf, struct vnode *vp)
{
	struct mount *mp;

	if ((mp = atomic_load_ptr(&vp->v_mount)) != NULL)
		sf->f_fsid = mp->mnt_stat.f_fsid;
}

/*
 * sf is one of getfsstat's: the mount the caller can see with its type,
 * source, and (as the jail shows it) the end of its path, "/" for the one
 * its root is on.
 */
static void
darwin_fsid_listed(struct thread *td, struct statfs *sf)
{
	struct prison *pr = td->td_ucred->cr_prison;
	struct mount *mp;
	size_t len, olen;
	bool match;

	olen = strlen(sf->f_mntonname);
	mtx_lock(&mountlist_mtx);
	TAILQ_FOREACH(mp, &mountlist, mnt_list) {
		if (mp->mnt_stat.f_type != sf->f_type ||
		    strcmp(mp->mnt_stat.f_mntfromname, sf->f_mntfromname) != 0 ||
		    prison_canseemount(td->td_ucred, mp) != 0)
			continue;
		len = strlen(mp->mnt_stat.f_mntonname);
		if (mp == pr->pr_root->v_mount)
			match = strcmp(sf->f_mntonname, "/") == 0;
		else
			match = len >= olen && strcmp(mp->mnt_stat.f_mntonname +
			    len - olen, sf->f_mntonname) == 0;
		if (match) {
			sf->f_fsid = mp->mnt_stat.f_fsid;
			break;
		}
	}
	mtx_unlock(&mountlist_mtx);
}

/* Whether sf (the caller's view of a mount) is a firmlink's */
static bool
darwin_statfs_firmlink(struct thread *td, const struct statfs *sf)
{

	return (strcmp(sf->f_fstypename, "nullfs") == 0 &&
	    darwin_apfs_sys_device(td, sf) != NULL);
}

/*
 * A firmlink's statfs is its volume's (see darwin_firmlink): the Data
 * volume's, at darwin_apfs.c's path for it.
 */
static void
darwin_statfs_volume(struct thread *td, struct statfs *sf)
{
	struct statfs *vsf;

	if (!darwin_statfs_firmlink(td, sf))
		return;
	vsf = malloc(sizeof(*vsf), M_STATFS, M_WAITOK);
	if (kern_statfs(td, "/System/Volumes/Data", UIO_SYSSPACE, vsf) == 0)
		*sf = *vsf;
	free(vsf, M_STATFS);
}

static int
darwin_statfs_out(const struct statfs *sf, void *uaddr)
{
	struct darwin_statfs64 *ds;
	int error;

	ds = malloc(sizeof(*ds), M_TEMP, M_WAITOK);
	darwin_statfs_conv(sf, ds);
	error = copyout(ds, uaddr, sizeof(*ds));
	free(ds, M_TEMP);
	return (error);
}

/* statfs64(path, buf) */
int
darwin_statfs64(struct thread *td, void *argp)
{
	register_t *a = argp;
	struct nameidata nd;
	struct statfs *sf;
	int error;

	sf = malloc(sizeof(*sf), M_STATFS, M_WAITOK);
	error = kern_statfs(td, (const char *)a[0], UIO_USERSPACE, sf);
	if (error == 0 && darwin_fsid_hidden(sf)) {
		NDINIT(&nd, LOOKUP, FOLLOW, UIO_USERSPACE, (const char *)a[0]);
		if (namei(&nd) == 0) {
			NDFREE_PNBUF(&nd);
			darwin_fsid_vnode(sf, nd.ni_vp);
			vrele(nd.ni_vp);
		}
	}
	if (error == 0) {
		darwin_statfs_volume(td, sf);
		error = darwin_statfs_out(sf, (void *)a[1]);
	}
	free(sf, M_STATFS);
	return (error);
}

/* fstatfs64(fd, buf) */
int
darwin_fstatfs64(struct thread *td, void *argp)
{
	register_t *a = argp;
	struct statfs *sf;
	struct file *fp;
	int error;

	sf = malloc(sizeof(*sf), M_STATFS, M_WAITOK);
	error = kern_fstatfs(td, (int)a[0], sf);
	if (error == 0 && darwin_fsid_hidden(sf) &&
	    getvnode(td, (int)a[0], &cap_fstatfs_rights, &fp) == 0) {
		darwin_fsid_vnode(sf, fp->f_vnode);
		fdrop(fp, td);
	}
	if (error == 0) {
		darwin_statfs_volume(td, sf);
		error = darwin_statfs_out(sf, (void *)a[1]);
	}
	free(sf, M_STATFS);
	return (error);
}

/*
 * getfsstat64(buf, bufsize, flags): the number of mounts with buf NULL,
 * else as many as fit, returning the count. Darwin's MNT_WAIT (1) and
 * MNT_NOWAIT (2) are FreeBSD's; MNT_DWAIT (4) is taken as MNT_WAIT (my
 * choice).
 */
int
darwin_getfsstat64(struct thread *td, void *argp)
{
	register_t *a = argp;
	struct darwin_statfs64 *ds;
	struct statfs *buf, *sp;
	size_t count, i, n, max;
	int error, mode;

	mode = (int)a[2] == 4 ? MNT_WAIT : (int)a[2];
	max = a[0] == 0 ? 0 : (size_t)a[1] / sizeof(struct darwin_statfs64);
	/*
	 * All of them (a buffer of the mounts there are, at most 1024), so
	 * the count leaves out the firmlinks too, which a Mac doesn't list
	 * (darwin_firmlink)
	 */
	buf = NULL;
	error = kern_getfsstat(td, &buf, 1024 * sizeof(struct statfs), &count,
	    UIO_SYSSPACE, mode);
	n = 0;
	if (error == 0 && buf != NULL) {
		ds = malloc(sizeof(*ds), M_TEMP, M_WAITOK);
		for (i = 0, sp = buf; i < count && error == 0; i++, sp++) {
			if (darwin_statfs_firmlink(td, sp))
				continue;
			if (n < max) {
				if (darwin_fsid_hidden(sp))
					darwin_fsid_listed(td, sp);
				darwin_statfs_conv(sp, ds);
				error = copyout(ds,
				    (struct darwin_statfs64 *)a[0] + n,
				    sizeof(*ds));
			}
			n++;
		}
		free(ds, M_TEMP);
	}
	free(buf, M_STATFS);
	if (error == 0)
		td->td_retval[0] = a[0] == 0 ? n : MIN(n, max);
	return (error);
}

/* ---- fileport_makeport, fileport_makefd (430, 431) ---- */

/* fileport_makeport(fd, &portname): mach.ko's mach_fileport.c. */
int
darwin_fileport_makeport(struct thread *td, void *argp)
{
	register_t *a = argp;
	mach_port_name_t name;
	int error;

	error = mach_fileport_makeport(td, (int)a[0], &name);
	if (error == 0 && (error = copyout(&name, (void *)a[1],
	    sizeof(name))) != 0)
		(void)mach_darwin_port_deallocate(name);
	return (error);
}

/* fileport_makefd(port): the new descriptor. */
int
darwin_fileport_makefd(struct thread *td, void *argp)
{
	register_t *a = argp;
	int error, fd;

	error = mach_fileport_makefd(td, (mach_port_name_t)a[0], &fd);
	if (error == 0)
		td->td_retval[0] = fd;
	return (error);
}

/* ---- getdirentries64 (344) ---- */

/* xnu bsd/sys/dirent.h (PRIVATE) */
#define	D_GETDIRENTRIES64_EXTENDED_BUFSIZE	1024
#define	D_GETDIRENTRIES64_EOF			0x1
/* xnu vfs_syscalls.c: sizeof(struct direntry) is 1048, d_name at 21 */
#define	D_DIRENT64_LEN(namlen)	(((namlen) + 32) & ~7)
#define	D_DIRENT64_NAMEOFF	21
#define	D_GETDIRENTRIES_MAXBUF	(64 * 1024)	/* per call (my choice) */

/*
 * getdirentries64(fd, buf, bufsize, *position), as xnu's: *position gets
 * the directory offset before the read, and a buffer of 1024 bytes or more
 * gives up its last 4 bytes to a flags word (EOF). Records are struct
 * direntry: d_ino u64, d_seekoff u64 (0, as xnu's conversion for
 * filesystems without extended readdir), d_reclen u16, d_namlen u16,
 * d_type u8, d_name, padded to 8. That length equals FreeBSD's
 * GENERIC_DIRSIZ, so a converted record never outgrows its source. EOF is
 * reported only by a read that returns nothing (FreeBSD has no eof flag
 * here); Libc then asks once more, which is all the flag saves.
 */
int
darwin_getdirentries64(struct thread *td, void *argp)
{
	register_t *a = argp;
	char *kbuf, *obuf, *p, *o, *end;
	struct dirent *dp;
	size_t bufsize, len;
	ssize_t resid;
	off_t base;
	uint32_t flags;
	uint16_t v16;
	uint64_t v64, root = 2;
	struct file *fp;
	struct mount *mp;
	int error;

	bufsize = (size_t)a[2];
	if (bufsize >= D_GETDIRENTRIES64_EXTENDED_BUFSIZE)
		bufsize -= sizeof(flags);
	bufsize = MIN(bufsize, D_GETDIRENTRIES_MAXBUF);
	kbuf = malloc(bufsize, M_TEMP, M_WAITOK);
	obuf = malloc(bufsize, M_TEMP, M_WAITOK | M_ZERO);
	error = kern_getdirentries(td, (int)a[0], kbuf, bufsize, &base, &resid,
	    UIO_SYSSPACE);
	if (error != 0)
		goto out;
	/* the ids are shown as stat shows them (darwin_fileid) */
	if (getvnode(td, (int)a[0], &cap_no_rights, &fp) == 0) {
		if ((mp = fp->f_vnode->v_mount) != NULL &&
		    vfs_busy(mp, 0) == 0) {
			root = darwin_fileid(mp, 2);
			vfs_unbusy(mp);
		}
		fdrop(fp, td);
	}
	end = kbuf + (bufsize - resid);
	for (p = kbuf, o = obuf; p < end; p += dp->d_reclen) {
		dp = (struct dirent *)p;
		len = D_DIRENT64_LEN(dp->d_namlen);
		if (p + offsetof(struct dirent, d_name) > end ||
		    dp->d_reclen == 0 || p + dp->d_reclen > end ||
		    o + len > obuf + bufsize) {
			error = EIO;		/* as xnu's "Bad dirent" */
			goto out;
		}
		v64 = darwin_fileid_swap(root, dp->d_fileno);
		memcpy(o, &v64, 8);			/* d_ino */
		/* d_seekoff at 8 stays 0 */
		v16 = len;
		memcpy(o + 16, &v16, 2);		/* d_reclen */
		v16 = dp->d_namlen;
		memcpy(o + 18, &v16, 2);		/* d_namlen */
		o[20] = dp->d_type;			/* DT_* are the same */
		memcpy(o + D_DIRENT64_NAMEOFF, dp->d_name, dp->d_namlen);
		o += len;
	}
	len = o - obuf;
	error = copyout(obuf, (void *)a[1], len);
	if (error == 0)
		error = copyout(&base, (void *)a[3], sizeof(base));
	if (error == 0 && (size_t)a[2] >= D_GETDIRENTRIES64_EXTENDED_BUFSIZE) {
		flags = len == 0 ? D_GETDIRENTRIES64_EOF : 0;
		error = copyout(&flags, (char *)a[1] + (size_t)a[2] -
		    sizeof(flags), sizeof(flags));
	}
	if (error == 0)
		td->td_retval[0] = len;
out:
	free(obuf, M_TEMP);
	free(kbuf, M_TEMP);
	return (error);
}

/* ---- Mach VM traps (-10, -12, -14), on the caller's own task ---- */

#define	D_VM_FLAGS_ANYWHERE	0x0001
#define	D_VM_FLAGS_OVERWRITE	0x4000
#define	D_KERN_SUCCESS		0
#define	D_KERN_INVALID_ADDRESS	1
#define	D_KERN_NO_SPACE		3
#define	D_KERN_INVALID_ARGUMENT	4

/*
 * Anonymous memory in the caller's address space, as mach_vm_allocate and
 * mach_vm_map (without a memory object) make it: *addr is the hint or the
 * fixed address, mask the alignment - 1, flags Mach's VM_FLAGS_*.
 */
static int
darwin_vm_alloc_anon(struct thread *td, uint64_t *addr, vm_size_t size,
    uint64_t mask, int flags, vm_prot_t prot)
{
	struct vmspace *vms = td->td_proc->p_vmspace;
	vm_map_t map = &vms->vm_map;
	int findspace, rv;

	size = round_page(size);
	if (size == 0)
		return (D_KERN_SUCCESS);
	if (flags & D_VM_FLAGS_ANYWHERE) {
		findspace = VMFS_OPTIMAL_SPACE;
		if (mask > PAGE_MASK)
			findspace = VMFS_ALIGNED_SPACE(flsll(mask));
		*addr = round_page((vm_offset_t)vms->vm_daddr +
		    lim_max(td, RLIMIT_DATA));
		rv = vm_map_find(map, NULL, 0, (vm_offset_t *)addr, size, 0,
		    findspace, prot, VM_PROT_ALL, 0);
	} else {
		if ((*addr & PAGE_MASK) != 0 || (*addr & mask) != 0)
			return (D_KERN_INVALID_ARGUMENT);
		if (flags & D_VM_FLAGS_OVERWRITE)
			(void)vm_map_remove(map, *addr, *addr + size);
		rv = vm_map_fixed(map, NULL, 0, *addr, size, prot, VM_PROT_ALL,
		    MAP_CHECK_EXCL);
	}
	return (rv == KERN_SUCCESS ? D_KERN_SUCCESS : D_KERN_NO_SPACE);
}

/* _kernelrpc_mach_vm_allocate_trap(target, *addr, size, flags) */
int
darwin_mach_vm_allocate(struct thread *td, void *argp)
{
	register_t *a = argp;
	uint64_t addr;
	int kr;

	if (copyin((void *)a[1], &addr, sizeof(addr)) != 0) {
		td->td_retval[0] = D_KERN_INVALID_ADDRESS;
		return (0);
	}
	kr = darwin_vm_alloc_anon(td, &addr, (vm_size_t)a[2], 0, (int)a[3],
	    VM_PROT_READ | VM_PROT_WRITE);
	if (kr == D_KERN_SUCCESS &&
	    copyout(&addr, (void *)a[1], sizeof(addr)) != 0)
		kr = D_KERN_INVALID_ADDRESS;
	td->td_retval[0] = kr;
	return (0);
}

/* _kernelrpc_mach_vm_map_trap(target, *addr, size, mask, flags, cur_protection) */
int
darwin_mach_vm_map(struct thread *td, void *argp)
{
	register_t *a = argp;
	uint64_t addr;
	int kr;

	if (copyin((void *)a[1], &addr, sizeof(addr)) != 0) {
		td->td_retval[0] = D_KERN_INVALID_ADDRESS;
		return (0);
	}
	kr = darwin_vm_alloc_anon(td, &addr, (vm_size_t)a[2], (uint64_t)a[3],
	    (int)a[4], (vm_prot_t)a[5] & VM_PROT_ALL);
	if (kr == D_KERN_SUCCESS &&
	    copyout(&addr, (void *)a[1], sizeof(addr)) != 0)
		kr = D_KERN_INVALID_ADDRESS;
	td->td_retval[0] = kr;
	return (0);
}

/* _kernelrpc_mach_vm_deallocate_trap(target, addr, size) */
int
darwin_mach_vm_deallocate(struct thread *td, void *argp)
{
	register_t *a = argp;
	vm_offset_t start = trunc_page((vm_offset_t)a[1]);
	vm_offset_t end = round_page((vm_offset_t)a[1] + (vm_size_t)a[2]);

	if (end > start)
		(void)vm_map_remove(&td->td_proc->p_vmspace->vm_map, start,
		    end);
	td->td_retval[0] = D_KERN_SUCCESS;
	return (0);
}

/* _kernelrpc_mach_vm_protect_trap(target, addr, size, set_maximum, prot) */
int
darwin_mach_vm_protect(struct thread *td, void *argp)
{
	register_t *a = argp;
	vm_offset_t start = trunc_page((vm_offset_t)a[1]);
	vm_offset_t end = round_page((vm_offset_t)a[1] + (vm_size_t)a[2]);
	vm_prot_t prot = (vm_prot_t)a[4] & VM_PROT_ALL;

	if (end <= start) {
		td->td_retval[0] = D_KERN_SUCCESS;
		return (0);
	}
	/* FreeBSD's vm_map uses the same KERN_* values as Mach. */
	td->td_retval[0] = vm_map_protect(&td->td_proc->p_vmspace->vm_map,
	    start, end, prot, prot, a[3] ? VM_MAP_PROTECT_SET_MAXPROT :
	    VM_MAP_PROTECT_SET_PROT);
	return (0);
}

/*
 * _kernelrpc_mach_vm_purgable_control_trap(target, addr, control, state *):
 * nothing here is ever purged, so every region is nonvolatile.  Getting
 * the state answers VM_PURGABLE_NONVOLATILE; setting it (to volatile or
 * empty) is accepted and the old state, nonvolatile, given back, as xnu
 * does for memory it keeps.  Purging all is a no-op.  analyticsd aborted
 * right after this trap was refused.
 */
#define	D_VM_PURGABLE_SET_STATE		0
#define	D_VM_PURGABLE_GET_STATE		1
#define	D_VM_PURGABLE_PURGE_ALL		2
#define	D_VM_PURGABLE_SET_STATE_FROM_KERNEL 3
#define	D_VM_PURGABLE_NONVOLATILE	0
int
darwin_mach_vm_purgable_control(struct thread *td, void *argp)
{
	register_t *a = argp;
	int state = D_VM_PURGABLE_NONVOLATILE;

	switch ((int)a[2]) {
	case D_VM_PURGABLE_PURGE_ALL:
		td->td_retval[0] = D_KERN_SUCCESS;
		return (0);
	case D_VM_PURGABLE_SET_STATE:
	case D_VM_PURGABLE_GET_STATE:
		break;
	default:
		td->td_retval[0] = D_KERN_INVALID_ARGUMENT;
		return (0);
	}
	td->td_retval[0] = copyout(&state, (void *)a[3], sizeof(state)) == 0 ?
	    D_KERN_SUCCESS : D_KERN_INVALID_ADDRESS;
	return (0);
}
