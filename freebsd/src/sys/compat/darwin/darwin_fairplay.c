/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * The FairPlayIOKit service, for macOS's identity service (adid, CoreADI):
 * setting up the Mac's identity with Apple ends in a call to Apple's
 * FairPlayIOKit driver, and without the service fails with -43004, so the
 * identity is never saved.
 *
 * No part of the driver is here.  A FreeBSD program runs Apple's own, as it
 * is, outside the kernel, and this file passes the calls on to it
 * (/dev/darwin_fairplay, darwin_fairplay.h) and its answers back.
 *
 * Only adid opens it: the driver decrypts protected media as well, which
 * isn't what this is for.  The entitlement the driver asks its clients for
 * is looked up here, and the driver checks the answer.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/conf.h>
#include <sys/fcntl.h>
#include <sys/filio.h>
#include <sys/jail.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/poll.h>
#include <sys/proc.h>
#include <sys/ptrace.h>
#include <sys/queue.h>
#include <sys/selinfo.h>
#include <sys/sx.h>
#include <sys/uio.h>

#include <sys/mach/iokit.h>

#include <compat/darwin/darwin.h>
#include <compat/darwin/darwin_fairplay.h>

#define	ENTRY_CLASSES(c)	c "\0IOService\0IORegistryEntry\0"

#define	kIOReturnSuccess	0
#define	kIOReturnNoMemory	0xe00002bd
#define	kIOReturnBadArgument	0xe00002c2
#define	kIOReturnNotPermitted	0xe00002e2
#define	kIOReturnNotReady	0xe00002d8
#define	kIOReturnTimeout	0xe00002d6
#define	kIOReturnAborted	0xe00002eb

#define	FPH_ENTITLEMENT	"com.apple.private.FairPlayIOKitUserClient.access"
#define	FPH_CLIENT	"adid"
#define	FPH_SECONDS	20	/* a call's answer */
#define	FPH_CONNS_MAX	32

static MALLOC_DEFINE(M_DARWIN_FAIRPLAY, "darwin_fairplay",
    "Darwin FairPlayIOKit calls");

struct fph_conn {
	uint32_t	id;
	uint64_t	host;		/* fph_host_gen when it opened */
};

/* A request; an open's and a call's is its caller's, who waits for it. */
struct fph_pending {
	TAILQ_ENTRY(fph_pending) link;
	struct fph_request req;
	struct proc	*p;		/* the caller */
	bool		read;		/* the program has it */
	bool		done;
	u_int		busy;		/* FPH_IOC_MEMORYs running */
	uint32_t	result;
	uint32_t	out_size;
	char		data[FPH_STRUCT_MAX];	/* the input, then the output */
};

static struct sx fph_lock;
SX_SYSINIT(fph, &fph_lock, "darwin fairplay");
static TAILQ_HEAD(, fph_pending) fph_pending =
    TAILQ_HEAD_INITIALIZER(fph_pending);
static uint32_t fph_next_id = 1;
static uint64_t fph_next_seq = 1;
static u_int fph_nconns;
static bool fph_host;			/* a program has the device open */
static uint64_t fph_host_gen;		/* counts them */
static struct selinfo fph_sel;
static struct cdev *fph_dev;

static void
fph_add(struct fph_pending *m)
{

	sx_assert(&fph_lock, SA_XLOCKED);
	m->req.seq = fph_next_seq++;
	TAILQ_INSERT_TAIL(&fph_pending, m, link);
	wakeup(&fph_pending);
	selwakeup(&fph_sel);
}

/* m to the program, and its answer: an IOReturn. */
static uint32_t
fph_ask(struct fph_pending *m)
{
	uint64_t gen = fph_host_gen;
	int error = 0, until;

	sx_assert(&fph_lock, SA_XLOCKED);
	m->p = curproc;
	fph_add(m);
	until = ticks + FPH_SECONDS * hz;
	while (!m->done && error == 0 && fph_host && fph_host_gen == gen) {
		if (until - ticks <= 0)
			error = EWOULDBLOCK;
		else
			error = sx_sleep(m, &fph_lock, PCATCH, "fairplay",
			    until - ticks);
	}
	/* the program may be at our memory */
	TAILQ_REMOVE(&fph_pending, m, link);
	while (m->busy != 0)
		(void)sx_sleep(&m->busy, &fph_lock, 0, "fairplm", 0);
	if (m->done)
		return (m->result);
	if (error == EWOULDBLOCK) {
		printf("darwin: FairPlay: no answer to call %u\n",
		    m->req.selector);
		return (kIOReturnTimeout);
	}
	return (error != 0 ? kIOReturnAborted : kIOReturnNotReady);
}

static int
fph_open(void *arg __unused, uint32_t type, struct proc *p, void **privp)
{
	struct fph_conn *fc;
	struct fph_pending *m;
	uint32_t kr;

	if (strcmp(p->p_comm, FPH_CLIENT) != 0 || !darwin_cs_platform(p))
		return (kIOReturnNotPermitted);
	fc = malloc(sizeof(*fc), M_DARWIN_FAIRPLAY, M_WAITOK | M_ZERO);
	m = malloc(sizeof(*m), M_DARWIN_FAIRPLAY, M_WAITOK | M_ZERO);
	m->req.kind = FPH_OPEN;
	m->req.pid = p->p_pid;
	m->req.entitled = darwin_cs_entitled(p, FPH_ENTITLEMENT);
	m->req.selector = type;
	sx_xlock(&fph_lock);
	if (!fph_host)
		kr = kIOReturnNotReady;
	else if (fph_nconns >= FPH_CONNS_MAX)
		kr = kIOReturnNoMemory;
	else {
		fph_nconns++;
		fc->host = fph_host_gen;
		fc->id = m->req.conn = fph_next_id++;
		kr = fph_ask(m);
		if (kr != kIOReturnSuccess)
			fph_nconns--;
	}
	sx_xunlock(&fph_lock);
	free(m, M_DARWIN_FAIRPLAY);
	if (kr != kIOReturnSuccess) {
		free(fc, M_DARWIN_FAIRPLAY);
		return (kr);
	}
	*privp = fc;
	return (kIOReturnSuccess);
}

static void
fph_close(void *priv)
{
	struct fph_conn *fc = priv;
	struct fph_pending *m;

	m = malloc(sizeof(*m), M_DARWIN_FAIRPLAY, M_WAITOK | M_ZERO);
	m->req.kind = FPH_CLOSED;
	m->req.conn = fc->id;
	sx_xlock(&fph_lock);
	fph_nconns--;
	if (fph_host && fc->host == fph_host_gen) {
		fph_add(m);
		m = NULL;	/* fph_dev_read frees it */
	}
	sx_xunlock(&fph_lock);
	free(m, M_DARWIN_FAIRPLAY);
	free(fc, M_DARWIN_FAIRPLAY);
}

static int
fph_method(void *priv, struct iokit_call *c)
{
	struct fph_conn *fc = priv;
	struct fph_pending *m;
	uint32_t kr, room = c->struct_out_size;

	c->struct_out_size = 0;
	c->scalar_out_cnt = 0;
	/* all of the driver's methods take and give one structure, inline */
	if (c->scalar_in_cnt != 0 || c->ool_in_size != 0 ||
	    c->ool_out_size != 0 || c->struct_in_size > FPH_STRUCT_MAX) {
		c->ool_out_size = 0;
		return (kIOReturnBadArgument);
	}
	if (room > FPH_STRUCT_MAX)
		room = FPH_STRUCT_MAX;
	m = malloc(sizeof(*m), M_DARWIN_FAIRPLAY, M_WAITOK | M_ZERO);
	m->req.kind = FPH_CALL;
	m->req.conn = fc->id;
	m->req.pid = curproc->p_pid;
	m->req.selector = c->selector;
	m->req.in_size = c->struct_in_size;
	m->req.out_size = room;
	if (c->struct_in_size != 0)
		memcpy(m->data, c->struct_in, c->struct_in_size);
	sx_xlock(&fph_lock);
	if (!fph_host || fc->host != fph_host_gen)
		kr = kIOReturnNotReady;
	else
		kr = fph_ask(m);
	sx_xunlock(&fph_lock);
	if (m->done && m->out_size != 0 && m->out_size <= room) {
		memcpy(c->struct_out, m->data, m->out_size);
		c->struct_out_size = m->out_size;
	}
	zfree(m, M_DARWIN_FAIRPLAY);
	return (kr);
}

static const struct iokit_uc_ops fph_ops = {
	.open = fph_open,
	.close = fph_close,
	.method = fph_method,
};

/* ---- /dev/darwin_fairplay, the program's side (darwin_fairplay.h) ---- */

static void
fph_host_gone(void *data __unused)
{
	struct fph_pending *m, *next;

	sx_xlock(&fph_lock);
	fph_host = false;
	TAILQ_FOREACH_SAFE(m, &fph_pending, link, next) {
		if (m->req.kind == FPH_CLOSED) {
			TAILQ_REMOVE(&fph_pending, m, link);
			free(m, M_DARWIN_FAIRPLAY);
		} else
			wakeup(m);
	}
	sx_xunlock(&fph_lock);
}

static int
fph_dev_open(struct cdev *dev __unused, int flags __unused,
    int type __unused, struct thread *td)
{
	int error;

	/* the program answers for Apple's driver: not from the jail */
	if (jailed(td->td_ucred))
		return (EPERM);
	sx_xlock(&fph_lock);
	if (fph_host) {
		sx_xunlock(&fph_lock);
		return (EBUSY);
	}
	fph_host = true;
	fph_host_gen++;
	sx_xunlock(&fph_lock);
	error = devfs_set_cdevpriv(&fph_host, fph_host_gone);
	if (error != 0)
		fph_host_gone(NULL);
	return (error);
}

/* The first request the program hasn't read. */
static struct fph_pending *
fph_first(void)
{
	struct fph_pending *m;

	sx_assert(&fph_lock, SA_XLOCKED);
	TAILQ_FOREACH(m, &fph_pending, link)
		if (!m->read)
			break;
	return (m);
}

/* A request the program has and hasn't answered. */
static struct fph_pending *
fph_find(uint64_t seq)
{
	struct fph_pending *m;

	sx_assert(&fph_lock, SA_XLOCKED);
	TAILQ_FOREACH(m, &fph_pending, link)
		if (m->req.seq == seq && m->read && !m->done)
			break;
	return (m);
}

static int
fph_dev_read(struct cdev *dev, struct uio *uio, int ioflag)
{
	struct fph_pending *m;
	int error;

	if (uio->uio_resid < sizeof(m->req) + FPH_STRUCT_MAX)
		return (EMSGSIZE);
	sx_xlock(&fph_lock);
	while ((m = fph_first()) == NULL) {
		if ((dev->si_flags & SI_NAMED) == 0)	/* destroy_dev */
			error = ENXIO;
		else if (ioflag & O_NONBLOCK)
			error = EAGAIN;
		else
			error = sx_sleep(&fph_pending, &fph_lock, PCATCH,
			    "fphread", 0);
		if (error != 0) {
			sx_xunlock(&fph_lock);
			return (error);
		}
	}
	m->read = true;
	/* (with the lock: m is its caller's) */
	error = uiomove(&m->req, sizeof(m->req), uio);
	if (error == 0 && m->req.in_size != 0)
		error = uiomove(m->data, m->req.in_size, uio);
	if (m->req.kind == FPH_CLOSED) {
		TAILQ_REMOVE(&fph_pending, m, link);
		free(m, M_DARWIN_FAIRPLAY);
	}
	sx_xunlock(&fph_lock);
	return (error);
}

static int
fph_dev_write(struct cdev *dev __unused, struct uio *uio, int ioflag __unused)
{
	struct fph_pending *m;
	struct fph_reply r;
	int error;

	if (uio->uio_resid < sizeof(r))
		return (EINVAL);
	error = uiomove(&r, sizeof(r), uio);
	if (error != 0)
		return (error);
	if (r.out_size != uio->uio_resid || r.out_size > FPH_STRUCT_MAX)
		return (EINVAL);
	sx_xlock(&fph_lock);
	if ((m = fph_find(r.seq)) == NULL)
		error = ENOENT;
	else if (r.out_size > m->req.out_size)
		error = EINVAL;
	else if ((error = uiomove(m->data, r.out_size, uio)) == 0) {
		m->result = r.result;
		m->out_size = r.out_size;
		m->done = true;
		wakeup(m);
	}
	sx_xunlock(&fph_lock);
	return (error);
}

/* The memory of a caller that waits for its answer. */
static int
fph_memory(struct fph_memory *fm, struct thread *td)
{
	struct fph_pending *m;
	struct iovec iov;
	struct uio uio;
	char *buf;
	int error = 0;

	if (fm->size == 0 || fm->size > FPH_MEMORY_MAX)
		return (EINVAL);
	buf = malloc(fm->size, M_DARWIN_FAIRPLAY, M_WAITOK);
	if (fm->write != 0)
		error = copyin((void *)(uintptr_t)fm->buf, buf, fm->size);
	if (error != 0)
		goto out;
	sx_xlock(&fph_lock);
	m = fph_find(fm->seq);
	if (m != NULL)
		m->busy++;	/* keeps m, and its caller in fph_ask */
	sx_xunlock(&fph_lock);
	if (m == NULL) {
		error = ENOENT;
		goto out;
	}
	iov.iov_base = buf;
	iov.iov_len = fm->size;
	uio.uio_iov = &iov;
	uio.uio_iovcnt = 1;
	uio.uio_offset = (off_t)fm->addr;
	uio.uio_resid = fm->size;
	uio.uio_segflg = UIO_SYSSPACE;
	uio.uio_rw = fm->write != 0 ? UIO_WRITE : UIO_READ;
	uio.uio_td = td;
	PHOLD(m->p);
	error = proc_rwmem(m->p, &uio, 0);
	PRELE(m->p);
	sx_xlock(&fph_lock);
	if (--m->busy == 0)
		wakeup(&m->busy);
	sx_xunlock(&fph_lock);
	if (error == 0 && uio.uio_resid != 0)
		error = EFAULT;
	if (error == 0 && fm->write == 0)
		error = copyout(buf, (void *)(uintptr_t)fm->buf, fm->size);
out:
	zfree(buf, M_DARWIN_FAIRPLAY);
	return (error);
}

static int
fph_dev_ioctl(struct cdev *dev __unused, u_long cmd, caddr_t data,
    int fflag __unused, struct thread *td)
{

	switch (cmd) {
	case FPH_IOC_MEMORY:
		return (fph_memory((struct fph_memory *)data, td));
	case FIONBIO:
	case FIOASYNC:
		return (0);
	}
	return (ENOTTY);
}

static int
fph_dev_poll(struct cdev *dev __unused, int events, struct thread *td)
{
	int revents = events & (POLLOUT | POLLWRNORM);

	sx_xlock(&fph_lock);
	if (fph_first() != NULL)
		revents |= events & (POLLIN | POLLRDNORM);
	else if (events & (POLLIN | POLLRDNORM))
		selrecord(td, &fph_sel);
	sx_xunlock(&fph_lock);
	return (revents);
}

/* destroy_dev waits for the threads in the functions above. */
static void
fph_dev_purge(struct cdev *dev __unused)
{

	wakeup(&fph_pending);
	selwakeup(&fph_sel);
}

static struct cdevsw fph_cdevsw = {
	.d_version =	D_VERSION,
	.d_name =	FPH_DEVICE,
	.d_open =	fph_dev_open,
	.d_read =	fph_dev_read,
	.d_write =	fph_dev_write,
	.d_ioctl =	fph_dev_ioctl,
	.d_poll =	fph_dev_poll,
	.d_purge =	fph_dev_purge,
};

/* Under res (IOResources), as the driver's IOKitPersonalities has it. */
void
darwin_fairplay_init(struct iokit_object *res)
{
	struct iokit_object *e;
	struct make_dev_args mda;
	int error;

	make_dev_args_init(&mda);
	mda.mda_flags = MAKEDEV_WAITOK | MAKEDEV_CHECKNAME;
	mda.mda_devsw = &fph_cdevsw;
	mda.mda_uid = UID_ROOT;
	mda.mda_gid = GID_WHEEL;
	mda.mda_mode = 0600;
	error = make_dev_s(&mda, &fph_dev, FPH_DEVICE);
	if (error != 0) {
		printf("darwin: /dev/%s: error %d\n", FPH_DEVICE, error);
		fph_dev = NULL;
		return;
	}
	e = iokit_entry_create(
	    ENTRY_CLASSES("com_apple_driver_FairPlayIOKit"),
	    "com_apple_driver_FairPlayIOKit");
	iokit_entry_set_property(e, "IOClass",
	    iokit_value_string("com_apple_driver_FairPlayIOKit"));
	iokit_entry_set_property(e, "IOMatchCategory",
	    iokit_value_string("FairPlayIOKit"));
	iokit_entry_set_property(e, "IOUserClientClass",
	    iokit_value_string("com_apple_driver_FairPlayIOKitUserClient"));
	iokit_entry_set_userclient(e,
	    "com_apple_driver_FairPlayIOKitUserClient", &fph_ops, NULL);
	iokit_entry_attach(e, res, IOKIT_PLANE_SERVICE);
}

/* Before iokit_registry_reset: the connections' closes find no program. */
void
darwin_fairplay_fini(void)
{

	if (fph_dev == NULL)
		return;
	destroy_dev(fph_dev);
	fph_dev = NULL;
	seldrain(&fph_sel);
}
