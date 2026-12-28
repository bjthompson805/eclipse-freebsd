/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * /dev/fsevents (xnu bsd/vfs/vfs_fsevents.c): file system change events
 * for fseventsd and coreservicesd's file-modification watcher.
 *
 * The device: opening it needs root (xnu: kauth_cred_issuser), and its one
 * ioctl, FSEVENTS_CLONE, makes a watcher: a new descriptor for the event
 * types the caller lists.  The watcher's ioctls are xnu's:
 * FSEVENTS_WANT_COMPACT_EVENTS and _EXTENDED_INFO (kept),
 * FSEVENTS_GET_CURRENT_ID (the newest event id it has seen),
 * FSEVENTS_DEVICE_FILTER (devices not to watch, at most 256) and
 * FSEVENTS_UNMOUNT_PENDING_ACK (EINVAL: no unmount is ever pending).
 *
 * No FreeBSD file system change is turned into an event yet, so a watcher
 * never has one, as on a Mac where nothing changes: a read waits (EAGAIN
 * when non-blocking), poll and EVFILT_READ never fire, and the current id
 * is 0, a new xnu watcher's.  coreservicesd aborted 10 s after starting
 * without the device ("fmodWatcherStart").
 *
 * The device and watchers belong to darwin.ko: it stays loaded while a
 * watcher is open (darwin_fsevents_busy).  Darwin's ioctls reach them
 * through darwin_ioctl.c (group 's' on these descriptors only).
 *
 * Also here: FreeBSD's inotify for Darling's FSEvents framework, which has
 * no fseventsd (darwin_host_inotify).
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/conf.h>
#include <sys/event.h>
#include <sys/fcntl.h>
#include <sys/file.h>
#include <sys/filedesc.h>
#include <sys/filio.h>
#include <sys/inotify.h>
#include <sys/ioccom.h>
#include <sys/kernel.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/specialfd.h>
#include <sys/stat.h>
#include <sys/syscallsubr.h>
#include <sys/ucred.h>
#include <sys/user.h>
#include <sys/vnode.h>

#include <compat/darwin/darwin.h>

static MALLOC_DEFINE(M_DARWIN_FSEV, "darwin_fsevents", "Darwin fsevents");

/* SDK sys/fsevents.h; the LP64 layouts */
struct darwin_fsev_clone_args {
	uint64_t	event_list;	/* int8_t *: one action per type */
	int32_t		num_events;
	int32_t		event_queue_depth;
	uint64_t	fd;		/* int32_t *: the new descriptor */
};
CTASSERT(sizeof(struct darwin_fsev_clone_args) == 24);

struct darwin_fsev_dev_filter_args {
	uint32_t	num_devices;
	uint64_t	devices;	/* dev_t * */
} __packed __aligned(4);
CTASSERT(sizeof(struct darwin_fsev_dev_filter_args) == 12);

#define	D_FSEVENTS_CLONE		_IOW('s', 1, struct darwin_fsev_clone_args)
#define	D_FSEVENTS_DEVICE_FILTER	\
	_IOW('s', 100, struct darwin_fsev_dev_filter_args)
#define	D_FSEVENTS_WANT_COMPACT_EVENTS	_IO('s', 101)
#define	D_FSEVENTS_WANT_EXTENDED_INFO	_IO('s', 102)
#define	D_FSEVENTS_GET_CURRENT_ID	_IOR('s', 103, uint64_t)
#define	D_FSEVENTS_UNMOUNT_PENDING_ACK	_IOW('s', 104, int32_t)	/* dev_t */
CTASSERT(D_FSEVENTS_CLONE == 0x80187301);
CTASSERT(D_FSEVENTS_GET_CURRENT_ID == 0x40087367);

#define	D_FSEV_MAX_EVENTS	4096	/* xnu: num_events 1..4096 */
#define	D_FSEV_MAX_DEVICES	256

struct darwin_fsev {
	int8_t		*events;	/* the caller's list, for when events come */
	int		nevents;
	int		depth;
	bool		compact;
	bool		extended;
};

static struct cdev *darwin_fsev_dev;
static u_int darwin_fsev_watchers;

static fo_rdwr_t	darwin_fsev_read;
static fo_rdwr_t	darwin_fsev_write;
static fo_ioctl_t	darwin_fsev_ioctl;
static fo_poll_t	darwin_fsev_poll;
static fo_kqfilter_t	darwin_fsev_kqfilter;
static fo_stat_t	darwin_fsev_stat;
static fo_close_t	darwin_fsev_close;
static fo_fill_kinfo_t	darwin_fsev_fill_kinfo;

static const struct fileops darwin_fsev_ops = {
	.fo_read = darwin_fsev_read,
	.fo_write = darwin_fsev_write,
	.fo_truncate = invfo_truncate,
	.fo_ioctl = darwin_fsev_ioctl,
	.fo_poll = darwin_fsev_poll,
	.fo_kqfilter = darwin_fsev_kqfilter,
	.fo_stat = darwin_fsev_stat,
	.fo_close = darwin_fsev_close,
	.fo_chmod = invfo_chmod,
	.fo_chown = invfo_chown,
	.fo_sendfile = invfo_sendfile,
	.fo_fill_kinfo = darwin_fsev_fill_kinfo,
};

/* ---- the watcher ---- */

/* No event ever comes: wait for a signal, or EAGAIN. */
static int
darwin_fsev_read(struct file *fp, struct uio *uio __unused,
    struct ucred *cred __unused, int flags __unused, struct thread *td __unused)
{
	int error;

	if ((fp->f_flag & FNONBLOCK) != 0)
		return (EAGAIN);
	while ((error = tsleep(fp->f_data, PCATCH, "fsevrd", 0)) == 0)
		;
	return (error);
}

/* xnu: fseventsf_write is EIO */
static int
darwin_fsev_write(struct file *fp __unused, struct uio *uio __unused,
    struct ucred *cred __unused, int flags __unused, struct thread *td __unused)
{

	return (EIO);
}

static int
darwin_fsev_ioctl(struct file *fp, u_long com, void *data,
    struct ucred *cred __unused, struct thread *td __unused)
{
	struct darwin_fsev *fs = fp->f_data;
	struct darwin_fsev_dev_filter_args *df;
	int32_t *devs;
	int error;

	switch (com) {
	case FIONBIO:
	case FIOASYNC:
		return (0);
	case D_FSEVENTS_WANT_COMPACT_EVENTS:
		fs->compact = true;
		return (0);
	case D_FSEVENTS_WANT_EXTENDED_INFO:
		fs->extended = true;
		return (0);
	case D_FSEVENTS_GET_CURRENT_ID:
		*(uint64_t *)data = 0;	/* no event seen */
		return (0);
	case D_FSEVENTS_DEVICE_FILTER:
		/* checked as xnu; nothing to filter yet */
		df = data;
		if (df->num_devices > D_FSEV_MAX_DEVICES)
			return (EINVAL);
		if (df->num_devices == 0)
			return (0);
		devs = malloc(df->num_devices * sizeof(*devs), M_DARWIN_FSEV,
		    M_WAITOK);
		error = copyin((void *)(uintptr_t)df->devices, devs,
		    df->num_devices * sizeof(*devs));
		free(devs, M_DARWIN_FSEV);
		return (error);
	case D_FSEVENTS_UNMOUNT_PENDING_ACK:
		return (EINVAL);	/* xnu: no unmount pending */
	default:
		return (EINVAL);
	}
}

static int
darwin_fsev_poll(struct file *fp __unused, int events __unused,
    struct ucred *cred __unused, struct thread *td __unused)
{

	return (0);
}

static void
darwin_fsev_kqdetach(struct knote *kn __unused)
{
}

static int
darwin_fsev_kqevent(struct knote *kn __unused, long hint __unused)
{

	return (0);
}

static const struct filterops darwin_fsev_rfiltops = {
	.f_isfd = 1,
	.f_detach = darwin_fsev_kqdetach,
	.f_event = darwin_fsev_kqevent,
};

static int
darwin_fsev_kqfilter(struct file *fp __unused, struct knote *kn)
{

	if (kn->kn_filter != EVFILT_READ)
		return (EINVAL);
	kn->kn_fop = &darwin_fsev_rfiltops;
	return (0);
}

static int
darwin_fsev_stat(struct file *fp __unused, struct stat *sb __unused,
    struct ucred *cred __unused)
{

	return (EOPNOTSUPP);
}

static int
darwin_fsev_close(struct file *fp, struct thread *td __unused)
{
	struct darwin_fsev *fs = fp->f_data;

	fp->f_ops = &badfileops;
	fp->f_data = NULL;
	free(fs->events, M_DARWIN_FSEV);
	free(fs, M_DARWIN_FSEV);
	atomic_subtract_int(&darwin_fsev_watchers, 1);
	return (0);
}

static int
darwin_fsev_fill_kinfo(struct file *fp __unused, struct kinfo_file *kif,
    struct filedesc *fdp __unused)
{

	kif->kf_type = KF_TYPE_UNKNOWN;
	return (0);
}

/* ---- the device ---- */

static int
darwin_fsev_open(struct cdev *dev __unused, int oflags __unused,
    int devtype __unused, struct thread *td)
{

	return (td->td_ucred->cr_uid == 0 ? 0 : EPERM);
}

/* FSEVENTS_CLONE: a new watcher, its descriptor copied out to args->fd. */
static int
darwin_fsev_clone(struct thread *td, struct darwin_fsev_clone_args *args)
{
	struct darwin_fsev *fs;
	struct file *fp;
	int error, fd;

	if (args->num_events <= 0 || args->num_events > D_FSEV_MAX_EVENTS)
		return (EINVAL);
	fs = malloc(sizeof(*fs), M_DARWIN_FSEV, M_WAITOK | M_ZERO);
	fs->nevents = args->num_events;
	fs->depth = args->event_queue_depth;
	fs->events = malloc(fs->nevents, M_DARWIN_FSEV, M_WAITOK);
	error = copyin((void *)(uintptr_t)args->event_list, fs->events,
	    fs->nevents);
	if (error == 0)
		error = falloc_caps(td, &fp, &fd, 0, NULL);
	if (error != 0) {
		free(fs->events, M_DARWIN_FSEV);
		free(fs, M_DARWIN_FSEV);
		return (error);
	}
	atomic_add_int(&darwin_fsev_watchers, 1);
	finit(fp, FREAD | FWRITE, DTYPE_NONE, fs, &darwin_fsev_ops);
	error = copyout(&fd, (void *)(uintptr_t)args->fd, sizeof(int32_t));
	if (error != 0)
		fdclose(td, fp, fd);
	fdrop(fp, td);
	return (error);
}

static int
darwin_fsev_devioctl(struct cdev *dev __unused, u_long com, caddr_t data,
    int fflag __unused, struct thread *td)
{

	if (com == D_FSEVENTS_CLONE)
		return (darwin_fsev_clone(td,
		    (struct darwin_fsev_clone_args *)data));
	return (EINVAL);
}

/* xnu: reading or writing the device itself is EIO */
static int
darwin_fsev_devrw(struct cdev *dev __unused, struct uio *uio __unused,
    int ioflag __unused)
{

	return (EIO);
}

static struct cdevsw darwin_fsev_cdevsw = {
	.d_version = D_VERSION,
	.d_name = "fsevents",
	.d_open = darwin_fsev_open,
	.d_read = darwin_fsev_devrw,
	.d_write = darwin_fsev_devrw,
	.d_ioctl = darwin_fsev_devioctl,
};

/*
 * Whether fd is /dev/fsevents or one of its watchers (darwin_ioctl.c sends
 * their group 's' commands through).
 */
bool
darwin_is_fsevents_fd(struct thread *td, int fd)
{
	struct file *fp;
	struct vnode *vp;
	bool r;

	if (fget(td, fd, &cap_ioctl_rights, &fp) != 0)
		return (false);
	vp = fp->f_vnode;
	r = fp->f_ops == &darwin_fsev_ops || (fp->f_type == DTYPE_VNODE &&
	    vp != NULL && vp->v_type == VCHR && darwin_fsev_dev != NULL &&
	    vp->v_rdev == darwin_fsev_dev);
	fdrop(fp, td);
	return (r);
}

/*
 * __mac_syscall("FreeBSD.inotify", call, arg): inotify(2) for Darling's
 * FSEvents framework (native_inotify.c), which would otherwise need an open
 * descriptor for every file it watches.  Not a macOS policy: another kernel
 * answers ENOPOLICY, and the framework then uses kqueue.  The events, read
 * with read(2), and the mask bits are FreeBSD's.
 */
#define	HOST_INOTIFY_INIT	1	/* arg unused; the new descriptor */
#define	HOST_INOTIFY_ADD	2	/* the watch descriptor */
#define	HOST_INOTIFY_RM		3

struct darwin_host_inotify_args {
	int32_t		fd;
	uint32_t	arg;		/* ADD: the mask; RM: the watch */
	uint64_t	path;		/* ADD: const char * */
};
CTASSERT(sizeof(struct darwin_host_inotify_args) == 16);

int
darwin_host_inotify(struct thread *td, int call, const void *uarg)
{
	struct darwin_host_inotify_args args;
	struct specialfd_inotify si;
	int error;

	if (call == HOST_INOTIFY_INIT) {
		si.flags = IN_NONBLOCK | IN_CLOEXEC;
		return (kern_specialfd(td, SPECIALFD_INOTIFY, &si));
	}
	if (call != HOST_INOTIFY_ADD && call != HOST_INOTIFY_RM)
		return (EINVAL);
	error = copyin(uarg, &args, sizeof(args));
	if (error != 0)
		return (error);
	if (call == HOST_INOTIFY_RM)
		return (kern_inotify_rm_watch(args.fd, args.arg, td));
	return (kern_inotify_add_watch(args.fd, AT_FDCWD,
	    (const char *)(uintptr_t)args.path, args.arg, td));
}

/* Whether a watcher is open (darwin.ko must not unload then). */
bool
darwin_fsevents_busy(void)
{

	return (atomic_load_int(&darwin_fsev_watchers) != 0);
}

int
darwin_fsevents_init(void)
{
	struct make_dev_args mda;

	make_dev_args_init(&mda);
	mda.mda_devsw = &darwin_fsev_cdevsw;
	mda.mda_uid = UID_ROOT;
	mda.mda_gid = GID_WHEEL;
	mda.mda_mode = 0644;
	return (make_dev_s(&mda, &darwin_fsev_dev, "fsevents"));
}

void
darwin_fsevents_fini(void)
{

	if (darwin_fsev_dev != NULL) {
		destroy_dev(darwin_fsev_dev);
		darwin_fsev_dev = NULL;
	}
}
