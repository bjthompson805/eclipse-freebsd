/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * The paravirtual video decoder's service, as a macOS virtual machine has
 * it (AppleVideoToolboxParavirtualization.kext): VideoToolbox in the Apple
 * root sends compressed frames to its "host" through it.  The host is a
 * FreeBSD program (darwin/pvvideo) on /dev/darwin_pvvideo; this file only
 * passes the messages on, and gives the program the memory of the surfaces
 * the pictures go to (darwin_pvvideo.h).
 *
 * VideoToolboxParavirtualizationSupport.framework is the client, once a
 * process.  VideoToolbox takes itself for a guest
 * (VTParavirtualizationIsRunningInGuest) exactly when this service opens,
 * takes a notification port and answers method 0: kern.hv_vmm_present
 * plays no part.  A guest passes over the decoders that are hardware
 * accelerated but not paravirtual, keeps the software ones, and tries the
 * host first.  So the service opens only while the program has the device;
 * without it, processes pick a decoder as if there were no service.  When
 * the program goes away, each session gets 'Bye!', the message of a host
 * that ends them all.
 *
 * Methods (all but 1 and 2 are IOConnectCallScalarMethod):
 *	0	in: a size.  out (exactly 3): the send buffer's size and
 *		address, the address of the queue of messages to the guest.
 *		Called again for a larger buffer; the queue has to stay.
 *	1, 2	in: a 16-byte UUID (struct), a session's; it starts, ends.
 *	3	in: the length of the message in the send buffer, then up to
 *		5 IOSurface IDs it refers to.  out: an OSStatus.
 *	4	the guest has stopped reading the queue: it is empty, or a
 *		message failed, and then the guest wants another wakeup.
 * The queue is an IODataQueue whose entries are messages of at most
 * 16384 bytes; the port gets a message when it stops being empty.
 *
 * A message is a box (numbers are big endian):
 *	0	u32	length, all of it
 *	4	u32	'vtpv'
 *	8	u32	type: '+dec' creates a decoder, 'dsta' starts its
 *			session, ...
 *	12	u32	flags: 1 a request to the host, 2 one to the guest, 4
 *			the host's reply, 8 the guest's; 16 more of the
 *			message follows in another
 *	16	u8[16]	the session's UUID
 *	32	u64	message number, which the reply carries
 *	40	u64	0
 *	48		parameters, each a box: u32 length, 'para', u32 name
 *			(',err', ',cod', ...), u32 kind, the value
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/conf.h>
#include <sys/endian.h>
#include <sys/fcntl.h>
#include <sys/filio.h>
#include <sys/jail.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/poll.h>
#include <sys/proc.h>
#include <sys/queue.h>
#include <sys/rwlock.h>
#include <sys/selinfo.h>
#include <sys/sx.h>
#include <sys/uio.h>

#include <vm/vm.h>
#include <vm/vm_param.h>
#include <vm/pmap.h>
#include <vm/vm_extern.h>
#include <vm/vm_map.h>
#include <vm/vm_object.h>
#include <vm/vm_page.h>
#include <vm/vm_pager.h>

#include <sys/mach/iokit.h>

#include <compat/darwin/darwin.h>
#include <compat/darwin/darwin_pvvideo.h>

#define	ENTRY_CLASSES(c)	c "\0IOService\0IORegistryEntry\0"

#define	kIOReturnSuccess	0
#define	kIOReturnNoMemory	0xe00002bd
#define	kIOReturnBadArgument	0xe00002c2
#define	kIOReturnUnsupported	0xe00002c7
#define	kIOReturnNotReady	0xe00002d8

#define	PVV_SETUP		0	/* the selectors */
#define	PVV_REGISTER		1
#define	PVV_DEREGISTER		2
#define	PVV_SEND		3
#define	PVV_QUEUE_EMPTIED	4

#define	PVV_QUEUE_SIZE		(256 * 1024)
/* the appendix (version, mach_msg_header_t) follows the entries */
#define	PVV_QUEUE_MEMORY	(DARWIN_DQ_HEADER + PVV_QUEUE_SIZE + 4 + 24)
/* messages waiting for the host: past this, the senders wait */
#define	PVV_PENDING_MAX		(64 * 1024 * 1024)
#define	PVV_SESSIONS_MAX	256	/* a connection's */

#define	PVV_MAGIC		0x76747076	/* 'vtpv' */
#define	PVV_BYE			0x42796521	/* 'Bye!' */
#define	PVV_FLAG_TO_GUEST	2
#define	PVV_HEADER		48
/* what VideoToolbox itself gives when there is no host (-19090) */
#define	PVV_REFUSED		((uint32_t)-19090)

static MALLOC_DEFINE(M_DARWIN_PVVIDEO, "darwin_pvvideo",
    "Darwin paravirtual video");

/* Memory shared with the client. */
struct pvv_mem {
	vm_object_t	obj;
	char		*kva;
	vm_size_t	size;
	vm_offset_t	uaddr;
};

/* a session, by its UUID */
struct pvv_session {
	LIST_ENTRY(pvv_session) link;
	uint8_t		uuid[PVV_UUID_SIZE];
};

struct pvv_conn {
	LIST_ENTRY(pvv_conn) link;
	uint32_t	id;
	pid_t		pid;		/* the opener */
	struct vmspace	*vm;		/* the opener's; compared only */
	struct pvv_mem	send;
	struct pvv_mem	queue;
	void		*port;		/* the notification port, or NULL */
	uint64_t	host;		/* pvv_host_gen when it opened */
	LIST_HEAD(, pvv_session) sessions;
	u_int		nsessions;
};

/* a message waiting for the host */
struct pvv_pending {
	STAILQ_ENTRY(pvv_pending) link;
	struct pvv_msg	msg;
	char		data[];
};

/*
 * Everything below, and in the connections.  It may be slept with
 * (allocations, copies, the surfaces' lock).
 */
static struct sx pvv_lock;
SX_SYSINIT(pvv, &pvv_lock, "darwin pvvideo");
static LIST_HEAD(, pvv_conn) pvv_conns = LIST_HEAD_INITIALIZER(pvv_conns);
static STAILQ_HEAD(, pvv_pending) pvv_pending =
    STAILQ_HEAD_INITIALIZER(pvv_pending);
static size_t pvv_pending_size;		/* their data */
static uint32_t pvv_next_id = 1;
static bool pvv_host;			/* a program has the device open */
static uint64_t pvv_host_gen;		/* counts them */
static struct selinfo pvv_sel;
static struct cdev *pvv_dev;
static darwin_seen_t pvv_seen;		/* unknown selectors logged */

static void
pvv_mem_free(struct pvv_mem *m)
{

	if (m->kva != NULL) {
		pmap_qremove((vm_offset_t)m->kva, atop(m->size));
		kva_free((vm_offset_t)m->kva, m->size);
	}
	if (m->obj != NULL)
		vm_object_deallocate(m->obj);	/* mappings keep theirs */
	memset(m, 0, sizeof(*m));
}

/* size bytes (in whole pages), zeroed, mapped in the kernel and the caller. */
static int
pvv_mem_alloc(struct pvv_mem *m, vm_size_t size)
{
	vm_map_t map = &curproc->p_vmspace->vm_map;
	vm_page_t *ma;
	vm_offset_t addr = 0;
	u_int i, n;

	memset(m, 0, sizeof(*m));
	m->size = round_page(size);
	n = atop(m->size);
	m->obj = vm_pager_allocate(OBJT_PHYS, NULL, m->size, VM_PROT_DEFAULT,
	    0, NULL);
	if (m->obj == NULL)
		return (kIOReturnNoMemory);
	m->kva = (char *)kva_alloc(m->size);
	if (m->kva == NULL) {
		pvv_mem_free(m);
		return (kIOReturnNoMemory);
	}
	ma = malloc(n * sizeof(*ma), M_DARWIN_PVVIDEO, M_WAITOK);
	VM_OBJECT_WLOCK(m->obj);
	for (i = 0; i < n; i++)
		ma[i] = vm_page_grab(m->obj, i, VM_ALLOC_ZERO);
	VM_OBJECT_WUNLOCK(m->obj);
	for (i = 0; i < n; i++) {
		vm_page_valid(ma[i]);
		vm_page_xunbusy(ma[i]);
	}
	pmap_qenter((vm_offset_t)m->kva, ma, n);
	free(ma, M_DARWIN_PVVIDEO);

	vm_object_reference(m->obj);
	if (vm_map_find(map, m->obj, 0, &addr, m->size, 0, VMFS_ANY_SPACE,
	    VM_PROT_READ | VM_PROT_WRITE, VM_PROT_READ | VM_PROT_WRITE, 0) !=
	    KERN_SUCCESS) {
		vm_object_deallocate(m->obj);
		pvv_mem_free(m);
		return (kIOReturnNoMemory);
	}
	(void)vm_map_inherit(map, addr, addr + m->size, VM_INHERIT_NONE);
	m->uaddr = addr;
	return (kIOReturnSuccess);
}

/* Take m out of the caller (its opener), if it is still all there. */
static void
pvv_mem_unmap(struct pvv_mem *m)
{
	vm_map_t map = &curproc->p_vmspace->vm_map;
	vm_map_entry_t entry;

	if (m->uaddr == 0)
		return;
	vm_map_lock(map);
	if (vm_map_lookup_entry(map, m->uaddr, &entry) &&
	    entry->start == m->uaddr && entry->end == m->uaddr + m->size &&
	    (entry->eflags & MAP_ENTRY_IS_SUB_MAP) == 0 &&
	    entry->object.vm_object == m->obj)
		(void)vm_map_delete(map, m->uaddr, m->uaddr + m->size);
	vm_map_unlock(map);
	m->uaddr = 0;
}

/* Whether the host pc opened under is still there. */
static bool
pvv_has_host(struct pvv_conn *pc)
{

	sx_assert(&pvv_lock, SA_XLOCKED);
	return (pvv_host && pc->host == pvv_host_gen);
}

/* A message for the host, from pc; its data (len bytes) is the caller's. */
static struct pvv_pending *
pvv_pending_new(struct pvv_conn *pc, uint32_t kind, uint32_t len)
{
	struct pvv_pending *m;

	m = malloc(sizeof(*m) + len, M_DARWIN_PVVIDEO, M_WAITOK);
	memset(&m->msg, 0, sizeof(m->msg));
	m->msg.kind = kind;
	m->msg.conn = pc->id;
	m->msg.pid = pc->pid;
	m->msg.length = len;
	return (m);
}

static void
pvv_pending_add(struct pvv_pending *m)
{

	sx_assert(&pvv_lock, SA_XLOCKED);
	STAILQ_INSERT_TAIL(&pvv_pending, m, link);
	pvv_pending_size += m->msg.length;
	wakeup(&pvv_pending);
	selwakeup(&pvv_sel);
}

/*
 * A message to pc's guest.  Returns 0, or an errno (EAGAIN: its queue is
 * full).
 */
static int
pvv_to_guest(struct pvv_conn *pc, const char *data, uint32_t len)
{
	bool wake;
	int error;

	sx_assert(&pvv_lock, SA_XLOCKED);
	if (pc->queue.kva == NULL)
		return (ENXIO);
	error = darwin_dataqueue_enqueue(pc->queue.kva,
	    DARWIN_DQ_HEADER + PVV_QUEUE_SIZE, data, len, &wake);
	if (error == 0 && wake && pc->port != NULL)
		(void)iokit_port_notify(pc->port, 0);
	return (error == ENOSPC ? EAGAIN : error);
}

/*
 * The guest has stopped reading its queue (method 4): wake it again if
 * there are messages left.  Its loop ends when the queue is empty, but also
 * after a message that failed (one of a session that has just ended), and
 * pvv_to_guest wakes it only for a queue that was empty: without this, all
 * the process's videos stood still from then on.
 */
static void
pvv_queue_left(struct pvv_conn *pc)
{
	volatile uint32_t *hdr = (volatile uint32_t *)pc->queue.kva;

	sx_assert(&pvv_lock, SA_XLOCKED);
	if (hdr == NULL || pc->port == NULL)
		return;
	/* its head and tail; only the guest moves the head, and it is here */
	if (atomic_load_acq_32(&hdr[1]) != hdr[2])
		(void)iokit_port_notify(pc->port, 0);
}

static int
pvv_open(void *arg __unused, uint32_t type __unused, struct proc *p,
    void **privp)
{
	struct pvv_conn *pc;

	pc = malloc(sizeof(*pc), M_DARWIN_PVVIDEO, M_WAITOK | M_ZERO);
	LIST_INIT(&pc->sessions);
	pc->pid = p->p_pid;
	pc->vm = p->p_vmspace;
	sx_xlock(&pvv_lock);
	if (!pvv_host) {
		sx_xunlock(&pvv_lock);
		free(pc, M_DARWIN_PVVIDEO);
		return (kIOReturnNotReady);
	}
	pc->host = pvv_host_gen;
	pc->id = pvv_next_id++;
	LIST_INSERT_HEAD(&pvv_conns, pc, link);
	sx_xunlock(&pvv_lock);
	*privp = pc;
	return (kIOReturnSuccess);
}

static void
pvv_close(void *priv)
{
	struct pvv_conn *pc = priv;
	struct pvv_session *s;

	sx_xlock(&pvv_lock);
	LIST_REMOVE(pc, link);
	if (pvv_has_host(pc))
		pvv_pending_add(pvv_pending_new(pc, PVV_CLOSED, 0));
	sx_xunlock(&pvv_lock);
	while ((s = LIST_FIRST(&pc->sessions)) != NULL) {
		LIST_REMOVE(s, link);
		free(s, M_DARWIN_PVVIDEO);
	}
	iokit_port_release(pc->port);
	pvv_mem_free(&pc->send);
	pvv_mem_free(&pc->queue);
	free(pc, M_DARWIN_PVVIDEO);
}

static void
pvv_notify_port(void *priv, uint32_t type __unused, void *port,
    uint64_t reference __unused)
{
	struct pvv_conn *pc = priv;
	void *old;

	sx_xlock(&pvv_lock);
	old = pc->port;
	pc->port = port;
	sx_xunlock(&pvv_lock);
	iokit_port_release(old);
}

/* Method 0: a send buffer of at least in[0] bytes, and the queue. */
static int
pvv_setup(struct pvv_conn *pc, struct iokit_call *c)
{
	struct pvv_mem m;
	int kr;

	if (c->scalar_in_cnt < 1 || c->scalar_out_cnt < 3 ||
	    c->scalar_in[0] == 0 || c->scalar_in[0] > PVV_SEND_MAX)
		return (kIOReturnBadArgument);
	if (pc->queue.obj == NULL) {
		kr = pvv_mem_alloc(&pc->queue, PVV_QUEUE_MEMORY);
		if (kr != kIOReturnSuccess)
			return (kr);
		*(uint32_t *)pc->queue.kva = PVV_QUEUE_SIZE;
	}
	if (pc->send.size < c->scalar_in[0]) {
		kr = pvv_mem_alloc(&m, c->scalar_in[0]);
		if (kr != kIOReturnSuccess)
			return (kr);
		/* the client sends under a lock, and only from the new one */
		pvv_mem_unmap(&pc->send);
		pvv_mem_free(&pc->send);
		pc->send = m;
	}
	c->scalar_out[0] = pc->send.size;
	c->scalar_out[1] = pc->send.uaddr;
	c->scalar_out[2] = pc->queue.uaddr;
	c->scalar_out_cnt = 3;
	return (kIOReturnSuccess);
}

/* Methods 1 and 2: a session starts, ends. */
static int
pvv_session(struct pvv_conn *pc, struct iokit_call *c)
{
	struct pvv_pending *m;
	struct pvv_session *s;

	if (c->struct_in == NULL || c->struct_in_size != PVV_UUID_SIZE)
		return (kIOReturnBadArgument);
	LIST_FOREACH(s, &pc->sessions, link)
		if (memcmp(s->uuid, c->struct_in, PVV_UUID_SIZE) == 0)
			break;
	if (c->selector == PVV_REGISTER) {
		if (s != NULL)
			return (kIOReturnBadArgument);
		if (pc->nsessions >= PVV_SESSIONS_MAX)
			return (kIOReturnNoMemory);
		s = malloc(sizeof(*s), M_DARWIN_PVVIDEO, M_WAITOK);
		memcpy(s->uuid, c->struct_in, PVV_UUID_SIZE);
		LIST_INSERT_HEAD(&pc->sessions, s, link);
		pc->nsessions++;
	} else {
		if (s == NULL)
			return (kIOReturnBadArgument);
		LIST_REMOVE(s, link);
		pc->nsessions--;
		free(s, M_DARWIN_PVVIDEO);
	}
	if (pvv_has_host(pc)) {
		m = pvv_pending_new(pc, c->selector == PVV_REGISTER ?
		    PVV_REGISTERED : PVV_DEREGISTERED, PVV_UUID_SIZE);
		memcpy(m->data, c->struct_in, PVV_UUID_SIZE);
		pvv_pending_add(m);
	}
	return (kIOReturnSuccess);
}

/* Method 3: a message to the host. */
static int
pvv_send(struct pvv_conn *pc, struct iokit_call *c)
{
	struct pvv_pending *m;
	uint64_t len;
	u_int i;

	if (c->scalar_in_cnt < 1 || c->scalar_out_cnt < 1 ||
	    c->scalar_in_cnt - 1 > PVV_SURFACES_MAX)
		return (kIOReturnBadArgument);
	len = c->scalar_in[0];
	if (len < PVV_HEADER || len > pc->send.size)
		return (kIOReturnBadArgument);
	c->scalar_out_cnt = 1;
	c->scalar_out[0] = PVV_REFUSED;
	if (!pvv_has_host(pc))
		return (kIOReturnSuccess);
	/* the client can change its buffer at any time: check the copy */
	m = pvv_pending_new(pc, PVV_MESSAGE, len);
	memcpy(m->data, pc->send.kva, len);
	if (be32dec(m->data) < PVV_HEADER || be32dec(m->data) > len ||
	    be32dec(m->data + 4) != PVV_MAGIC) {
		free(m, M_DARWIN_PVVIDEO);
		return (kIOReturnBadArgument);
	}
	m->msg.nsurfaces = c->scalar_in_cnt - 1;
	for (i = 0; i < m->msg.nsurfaces; i++)
		m->msg.surfaces[i] = (uint32_t)c->scalar_in[1 + i];
	while (pvv_pending_size + len > PVV_PENDING_MAX) {
		if (sx_sleep(&pvv_pending_size, &pvv_lock, PCATCH, "pvvsend",
		    0) != 0 || !pvv_has_host(pc)) {
			free(m, M_DARWIN_PVVIDEO);
			return (kIOReturnSuccess);
		}
	}
	pvv_pending_add(m);
	c->scalar_out[0] = 0;
	return (kIOReturnSuccess);
}

static int
pvv_method(void *priv, struct iokit_call *c)
{
	struct pvv_conn *pc = priv;
	int kr;

	c->struct_out_size = 0;
	c->ool_out_size = 0;
	/* the buffers are mapped in the opener, not in who was sent the port */
	if (curproc->p_vmspace != pc->vm)
		return (kIOReturnBadArgument);
	switch (c->selector) {
	case PVV_SETUP:
	case PVV_SEND:
		sx_xlock(&pvv_lock);
		kr = c->selector == PVV_SETUP ? pvv_setup(pc, c) :
		    pvv_send(pc, c);
		sx_xunlock(&pvv_lock);
		return (kr);
	case PVV_REGISTER:
	case PVV_DEREGISTER:
		c->scalar_out_cnt = 0;
		sx_xlock(&pvv_lock);
		kr = pvv_session(pc, c);
		sx_xunlock(&pvv_lock);
		return (kr);
	case PVV_QUEUE_EMPTIED:
		c->scalar_out_cnt = 0;
		sx_xlock(&pvv_lock);
		pvv_queue_left(pc);
		sx_xunlock(&pvv_lock);
		return (kIOReturnSuccess);
	}
	darwin_iokit_log_call("pvvideo", pvv_seen, c);
	c->scalar_out_cnt = 0;
	return (kIOReturnUnsupported);
}

static const struct iokit_uc_ops pvv_ops = {
	.open = pvv_open,
	.close = pvv_close,
	.method = pvv_method,
	.notify_port = pvv_notify_port,
};

/* ---- /dev/darwin_pvvideo, the host's side (darwin_pvvideo.h) ---- */

/* The host's last close: its guests' sessions end. */
static void
pvv_host_gone(void *data __unused)
{
	char bye[PVV_HEADER];
	struct pvv_conn *pc;
	struct pvv_pending *m;
	struct pvv_session *s;

	memset(bye, 0, sizeof(bye));
	be32enc(bye, sizeof(bye));
	be32enc(bye + 4, PVV_MAGIC);
	be32enc(bye + 8, PVV_BYE);
	be32enc(bye + 12, PVV_FLAG_TO_GUEST);

	sx_xlock(&pvv_lock);
	LIST_FOREACH(pc, &pvv_conns, link) {
		if (!pvv_has_host(pc))
			continue;
		LIST_FOREACH(s, &pc->sessions, link) {
			memcpy(bye + 16, s->uuid, PVV_UUID_SIZE);
			(void)pvv_to_guest(pc, bye, sizeof(bye));
		}
	}
	pvv_host = false;
	while ((m = STAILQ_FIRST(&pvv_pending)) != NULL) {
		STAILQ_REMOVE_HEAD(&pvv_pending, link);
		free(m, M_DARWIN_PVVIDEO);
	}
	pvv_pending_size = 0;
	wakeup(&pvv_pending_size);
	sx_xunlock(&pvv_lock);
}

static int
pvv_dev_open(struct cdev *dev __unused, int flags __unused,
    int type __unused, struct thread *td)
{
	int error;

	/* the host sees every guest's video: not from the Apple jail */
	if (jailed(td->td_ucred))
		return (EPERM);
	sx_xlock(&pvv_lock);
	if (pvv_host) {
		sx_xunlock(&pvv_lock);
		return (EBUSY);
	}
	pvv_host = true;
	pvv_host_gen++;
	sx_xunlock(&pvv_lock);
	error = devfs_set_cdevpriv(&pvv_host, pvv_host_gone);
	if (error != 0)
		pvv_host_gone(NULL);
	return (error);
}

static int
pvv_dev_read(struct cdev *dev, struct uio *uio, int ioflag)
{
	struct pvv_pending *m;
	int error;

	sx_xlock(&pvv_lock);
	while ((m = STAILQ_FIRST(&pvv_pending)) == NULL) {
		if ((dev->si_flags & SI_NAMED) == 0) {	/* destroy_dev */
			sx_xunlock(&pvv_lock);
			return (ENXIO);
		}
		if (ioflag & O_NONBLOCK) {
			sx_xunlock(&pvv_lock);
			return (EAGAIN);
		}
		error = sx_sleep(&pvv_pending, &pvv_lock, PCATCH, "pvvread",
		    0);
		if (error != 0) {
			sx_xunlock(&pvv_lock);
			return (error);
		}
	}
	if (uio->uio_resid < sizeof(m->msg) + m->msg.length) {
		sx_xunlock(&pvv_lock);
		return (EMSGSIZE);
	}
	STAILQ_REMOVE_HEAD(&pvv_pending, link);
	pvv_pending_size -= m->msg.length;
	wakeup(&pvv_pending_size);
	sx_xunlock(&pvv_lock);
	error = uiomove(&m->msg, sizeof(m->msg), uio);
	if (error == 0)
		error = uiomove(m->data, m->msg.length, uio);
	free(m, M_DARWIN_PVVIDEO);
	return (error);
}

static int
pvv_dev_write(struct cdev *dev __unused, struct uio *uio, int ioflag __unused)
{
	struct pvv_conn *pc;
	struct pvv_msg msg;
	char *data;
	int error;

	if (uio->uio_resid < sizeof(msg))
		return (EINVAL);
	error = uiomove(&msg, sizeof(msg), uio);
	if (error != 0)
		return (error);
	if (msg.kind != PVV_MESSAGE || msg.length < PVV_HEADER ||
	    msg.length > PVV_RECEIVE_MAX || msg.length != uio->uio_resid)
		return (EINVAL);
	data = malloc(msg.length, M_DARWIN_PVVIDEO, M_WAITOK);
	error = uiomove(data, msg.length, uio);
	if (error == 0) {
		sx_xlock(&pvv_lock);
		LIST_FOREACH(pc, &pvv_conns, link)
			if (pc->id == msg.conn)
				break;
		error = pc == NULL || !pvv_has_host(pc) ? ENXIO :
		    pvv_to_guest(pc, data, msg.length);
		sx_xunlock(&pvv_lock);
	}
	free(data, M_DARWIN_PVVIDEO);
	return (error);
}

static int
pvv_dev_poll(struct cdev *dev __unused, int events, struct thread *td)
{
	int revents = events & (POLLOUT | POLLWRNORM);

	sx_xlock(&pvv_lock);
	if (!STAILQ_EMPTY(&pvv_pending))
		revents |= events & (POLLIN | POLLRDNORM);
	else if (events & (POLLIN | POLLRDNORM))
		selrecord(td, &pvv_sel);
	sx_xunlock(&pvv_lock);
	return (revents);
}

static int
pvv_dev_ioctl(struct cdev *dev __unused, u_long cmd, caddr_t data,
    int fflag __unused, struct thread *td __unused)
{
	struct pvv_surface *ps = (struct pvv_surface *)data;
	vm_object_t obj;
	vm_size_t size;
	uint64_t shape[5];

	switch (cmd) {
	case PVV_IOC_SURFACE:
		if (!darwin_iosurface_object(ps->id, ps->plane, &obj, &size,
		    shape))
			return (EINVAL);
		vm_object_deallocate(obj);
		ps->size = size;
		ps->width = shape[0];
		ps->height = shape[1];
		ps->stride = shape[2];
		ps->format = shape[3];
		ps->offset = shape[4];
		ps->pad = 0;
		return (0);
	case FIONBIO:
	case FIOASYNC:
		return (0);
	}
	return (ENOTTY);
}

static int
pvv_dev_mmap_single(struct cdev *dev __unused, vm_ooffset_t *offset,
    vm_size_t size, struct vm_object **objp, int nprot)
{
	vm_object_t obj;
	vm_ooffset_t off;
	vm_size_t osize;
	uint64_t shape[5];

	if (*offset < 0 || (nprot & VM_PROT_EXECUTE) != 0)
		return (EINVAL);
	off = *offset & (((vm_ooffset_t)1 << PVV_SURFACE_SHIFT) - 1);
	if (!darwin_iosurface_object(*offset >> PVV_SURFACE_SHIFT, 0, &obj,
	    &osize, shape))
		return (EINVAL);
	/* its state page, after its data, isn't the host's */
	if (off > osize || size > osize - off) {
		vm_object_deallocate(obj);
		return (EINVAL);
	}
	*offset = off;
	*objp = obj;
	return (0);
}

/* destroy_dev waits for the threads in the functions above. */
static void
pvv_dev_purge(struct cdev *dev __unused)
{

	wakeup(&pvv_pending);
	selwakeup(&pvv_sel);
}

static struct cdevsw pvv_cdevsw = {
	.d_version =	D_VERSION,
	.d_name =	PVV_DEVICE,
	.d_open =	pvv_dev_open,
	.d_read =	pvv_dev_read,
	.d_write =	pvv_dev_write,
	.d_poll =	pvv_dev_poll,
	.d_ioctl =	pvv_dev_ioctl,
	.d_mmap_single = pvv_dev_mmap_single,
	.d_purge =	pvv_dev_purge,
};

/*
 * Under res (IOResources); matched by class, as
 * IOServiceMatching("AppleVideoToolboxParavirtualizationDriver").  A
 * virtual machine has it under its AppleVirtIOTransport.
 */
void
darwin_pvvideo_init(struct iokit_object *res)
{
	struct iokit_object *e;
	struct make_dev_args mda;
	int error;

	make_dev_args_init(&mda);
	mda.mda_flags = MAKEDEV_WAITOK | MAKEDEV_CHECKNAME;
	mda.mda_devsw = &pvv_cdevsw;
	mda.mda_uid = UID_ROOT;
	mda.mda_gid = GID_WHEEL;
	mda.mda_mode = 0600;
	error = make_dev_s(&mda, &pvv_dev, PVV_DEVICE);
	if (error != 0) {
		printf("darwin: /dev/%s: error %d\n", PVV_DEVICE, error);
		pvv_dev = NULL;
		return;
	}
	memset(pvv_seen, 0, sizeof(pvv_seen));
	e = iokit_entry_create(
	    ENTRY_CLASSES("AppleVideoToolboxParavirtualizationDriver"),
	    "AppleVideoToolboxParavirtualizationDriver");
	iokit_entry_set_property(e, "IOClass",
	    iokit_value_string("AppleVideoToolboxParavirtualizationDriver"));
	iokit_entry_set_property(e, "IOUserClientClass",
	    iokit_value_string("AppleVideoToolboxParavirtualizationUserClient"));
	iokit_entry_set_userclient(e,
	    "AppleVideoToolboxParavirtualizationUserClient", &pvv_ops, NULL);
	iokit_entry_attach(e, res, IOKIT_PLANE_SERVICE);
}

/* Before iokit_registry_reset: the connections' closes find no host. */
void
darwin_pvvideo_fini(void)
{

	if (pvv_dev == NULL)
		return;
	destroy_dev(pvv_dev);
	pvv_dev = NULL;
	seldrain(&pvv_sel);
}
