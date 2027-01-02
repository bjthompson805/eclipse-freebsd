/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * IOSurfaceSharedEvent: a 64-bit value that only grows, which processes
 * share by a Mach port and read in place, and wait on or ask to be told
 * of.  CAMetalDisplayLink paces itself by them (the Language Chooser's
 * animation got one update and stopped: "IOSurfaceSharedEventAdd-
 * EventListener failed: e00002c7").  All of it goes through the
 * IOSurfaceRoot connection (IOSurface.framework):
 *
 *   method 36  -[IOSurfaceSharedEvent initWithOptions:]: scalar in the
 *		options; out {the event's port name in the caller, the address
 *		of its value there}.
 *   method 38  initWithMachPort: (and initWithOptions: after 36): scalar in
 *		a port name; out {an ID, the value's address, the global trace
 *		object ID, the options}.  The value's page is mapped read-only,
 *		once per connection.
 *   method 39  IOSurfaceSharedEventNotifyEventListener: scalars {port name,
 *		the listener (an object pointer), the event object, a block,
 *		the value}: when the value reaches it, the listener's port gets
 *		an async completion with args {block, event object, value}
 *		(IOSurface's callout runs the block, then releases what 39's
 *		caller retained).  Once each.
 *   method 40  IOSurfaceSharedEventAddEventListener: ASYNC, no arguments:
 *		the listener's notification port (the wake port) and the
 *		reference {0, callout, the listener object}, which 39 and 41
 *		name it by.
 *   method 41  RemoveEventListener: scalar the listener object.
 *   trap 6     waitUntilSignaledValue:timeoutMS: (port name, value,
 *		timeout in ms): 0 once the value is reached, else a timeout.
 *   trap 7     setSignaledValue: (port name, value).
 *
 * An event lives while its port has senders (mach_dobj) or a request
 * waits on it.  Its value is the first u64 of one 16K block of physical
 * memory (an OBJT_PHYS object, as a surface's state page), written here
 * through the direct map.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/limits.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/queue.h>
#include <sys/rwlock.h>
#include <sys/sx.h>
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

#define	kIOReturnSuccess	0
#define	kIOReturnNoMemory	((int)0xe00002bd)
#define	kIOReturnBadArgument	((int)0xe00002c2)
#define	kIOReturnTimeout	((int)0xe00002d6)
#define	kIOReturnAborted	((int)0xe00002eb)
#define	kIOReturnNotFound	((int)0xe00002f0)

#define	IOSEV_M_CREATE		36
#define	IOSEV_M_IMPORT		38
#define	IOSEV_M_NOTIFY		39
#define	IOSEV_M_ADD_LISTENER	40
#define	IOSEV_M_REMOVE_LISTENER	41
#define	IOSEV_T_WAIT		6
#define	IOSEV_T_SIGNAL		7

#define	IOSEV_WAIT_FOREVER_MS	(24ULL * 3600 * 1000)
#define	IOSEV_REF_MAX		8	/* kOSAsyncRef64Count */
#define	IOSEV_REF_REFCON	2	/* kIOAsyncCalloutRefconIndex */

static MALLOC_DEFINE(M_DARWIN_IOSEV, "darwin_iosev", "IOSurfaceSharedEvent");

struct iosev_waiter;

struct iosev {
	LIST_ENTRY(iosev) link;
	void		*port;		/* mach_dobj; NULL once its senders went */
	vm_object_t	obj;		/* the value's 16K block */
	volatile uint64_t *value;	/* its first u64, in the direct map */
	uint64_t	id, options;
	u_int		refs;		/* the port's, waiters', sleepers' */
	TAILQ_HEAD(, iosev_waiter) waiters;
};

/* method 40: a listener's notification port and reference */
struct iosev_listener {
	LIST_ENTRY(iosev_listener) link;
	void		*wake;		/* a send right, ours */
	uint64_t	ref[IOSEV_REF_MAX];
	LIST_HEAD(, iosev_waiter) waiters;
};

/* method 39: tell listener when ev reaches value */
struct iosev_waiter {
	TAILQ_ENTRY(iosev_waiter) elink;
	LIST_ENTRY(iosev_waiter) llink;
	struct iosev	*ev;
	struct iosev_listener *l;
	uint64_t	value, block, evobj;
};

/* an event's value mapped into a connection's process */
struct iosev_map {
	LIST_ENTRY(iosev_map) link;
	struct iosev	*ev;		/* not a reference: compared only */
	uint64_t	id;
	vm_offset_t	addr;
};

struct darwin_iosev_conn {
	struct vmspace	*vm;
	LIST_HEAD(, iosev_listener) listeners;
	LIST_HEAD(, iosev_map) maps;
};

static struct sx iosev_sx;
SX_SYSINIT(darwin_iosev, &iosev_sx, "darwin IOSurfaceSharedEvents");
static LIST_HEAD(, iosev) iosevs = LIST_HEAD_INITIALIZER(iosevs);
static uint64_t iosev_next_id = 1;

static void iosev_no_senders(void *port);
static const struct mach_dobj_ops iosev_port_ops = {
	.name = "IOSurfaceSharedEvent",
	.no_senders = iosev_no_senders,
};

static void
iosev_rele(struct iosev *ev)
{

	sx_assert(&iosev_sx, SA_XLOCKED);
	if (--ev->refs != 0)
		return;
	KASSERT(TAILQ_EMPTY(&ev->waiters), ("iosev freed with waiters"));
	LIST_REMOVE(ev, link);
	vm_object_deallocate(ev->obj);	/* mappings keep their own */
	free(ev, M_DARWIN_IOSEV);
}

static struct iosev *
iosev_create(uint64_t options)
{
	struct iosev *ev;
	vm_page_t m;

	ev = malloc(sizeof(*ev), M_DARWIN_IOSEV, M_WAITOK | M_ZERO);
	ev->obj = vm_pager_allocate(OBJT_PHYS, NULL, DARWIN_GPU_PAGE,
	    VM_PROT_DEFAULT, 0, NULL);
	if (ev->obj == NULL) {
		free(ev, M_DARWIN_IOSEV);
		return (NULL);
	}
	VM_OBJECT_WLOCK(ev->obj);
	m = vm_page_grab(ev->obj, 0, VM_ALLOC_ZERO);
	VM_OBJECT_WUNLOCK(ev->obj);
	ev->value = (volatile uint64_t *)PHYS_TO_DMAP(VM_PAGE_TO_PHYS(m));
	memset(__DEVOLATILE(void *, ev->value), 0, PAGE_SIZE);
	vm_page_valid(m);
	vm_page_xunbusy(m);
	ev->options = options;
	TAILQ_INIT(&ev->waiters);
	sx_xlock(&iosev_sx);
	ev->id = iosev_next_id++;
	ev->port = mach_dobj_port_alloc(ev, &iosev_port_ops);
	if (ev->port == NULL) {
		sx_xunlock(&iosev_sx);
		vm_object_deallocate(ev->obj);
		free(ev, M_DARWIN_IOSEV);
		return (NULL);
	}
	ev->refs = 1;			/* the port's */
	LIST_INSERT_HEAD(&iosevs, ev, link);
	sx_xunlock(&iosev_sx);
	return (ev);
}

static void
iosev_no_senders(void *port)
{
	struct iosev *ev;

	sx_xlock(&iosev_sx);
	LIST_FOREACH(ev, &iosevs, link)
		if (ev->port == port)
			break;
	if (ev != NULL && mach_dobj_senders(port) == 0) {
		mach_dobj_port_destroy(port);
		ev->port = NULL;
		iosev_rele(ev);
	}
	sx_xunlock(&iosev_sx);
}

/* the event a port name in the caller's space names; iosev_sx held */
static struct iosev *
iosev_from_name(uint64_t name)
{
	struct iosev *ev;
	void *port;

	ev = mach_dobj_lookup((mach_port_name_t)name, &iosev_port_ops, &port);
	if (ev == NULL || ev->port != port)
		return (NULL);
	return (ev);
}

/* ev's value in ec's process, mapped read-only once; iosev_sx held */
static int
iosev_map(struct darwin_iosev_conn *ec, struct iosev *ev, vm_offset_t *addrp)
{
	struct iosev_map *mp;
	vm_offset_t addr = 0;
	vm_map_t map;
	int rv;

	LIST_FOREACH(mp, &ec->maps, link)
		if (mp->ev == ev && mp->id == ev->id) {
			*addrp = mp->addr;
			return (kIOReturnSuccess);
		}
	if (curproc->p_vmspace != ec->vm)
		return (kIOReturnBadArgument);
	map = &ec->vm->vm_map;
	vm_object_reference(ev->obj);
	rv = vm_map_find(map, ev->obj, 0, &addr, DARWIN_GPU_PAGE, 0,
	    VMFS_ALIGNED_SPACE(ilog2(DARWIN_GPU_PAGE)), VM_PROT_READ,
	    VM_PROT_READ, 0);
	if (rv != KERN_SUCCESS) {
		vm_object_deallocate(ev->obj);
		return (kIOReturnNoMemory);
	}
	(void)vm_map_inherit(map, addr, addr + DARWIN_GPU_PAGE,
	    VM_INHERIT_NONE);
	mp = malloc(sizeof(*mp), M_DARWIN_IOSEV, M_WAITOK | M_ZERO);
	mp->ev = ev;
	mp->id = ev->id;
	mp->addr = addr;
	LIST_INSERT_HEAD(&ec->maps, mp, link);
	*addrp = addr;
	return (kIOReturnSuccess);
}

/* the waiter's notification, then the waiter gone; iosev_sx held */
static void
iosev_waiter_done(struct iosev_waiter *w, bool notify)
{
	uint64_t args[3];

	if (notify) {
		args[0] = w->block;
		args[1] = w->evobj;
		args[2] = *w->ev->value;
		(void)iokit_port_async_result(w->l->wake, w->l->ref,
		    kIOReturnSuccess, args, 3);
	}
	TAILQ_REMOVE(&w->ev->waiters, w, elink);
	LIST_REMOVE(w, llink);
	iosev_rele(w->ev);
	free(w, M_DARWIN_IOSEV);
}

/* ev's value is now v: the waiters it satisfies, and sleepers; iosev_sx held */
static void
iosev_signal(struct iosev *ev, uint64_t v)
{
	struct iosev_waiter *w, *tw;

	*ev->value = v;
	TAILQ_FOREACH_SAFE(w, &ev->waiters, elink, tw)
		if (w->value <= v)
			iosev_waiter_done(w, true);
	wakeup(ev);
}

static struct iosev_listener *
iosev_listener_find(struct darwin_iosev_conn *ec, uint64_t refcon)
{
	struct iosev_listener *l;

	LIST_FOREACH(l, &ec->listeners, link)
		if (l->ref[IOSEV_REF_REFCON] == refcon)
			return (l);
	return (NULL);
}

static void
iosev_listener_free(struct iosev_listener *l)
{
	struct iosev_waiter *w;

	sx_assert(&iosev_sx, SA_XLOCKED);
	while ((w = LIST_FIRST(&l->waiters)) != NULL)
		iosev_waiter_done(w, false);
	LIST_REMOVE(l, link);
	iokit_port_release(l->wake);
	free(l, M_DARWIN_IOSEV);
}

struct darwin_iosev_conn *
darwin_iosev_conn_new(struct vmspace *vm)
{
	struct darwin_iosev_conn *ec;

	ec = malloc(sizeof(*ec), M_DARWIN_IOSEV, M_WAITOK | M_ZERO);
	ec->vm = vm;
	LIST_INIT(&ec->listeners);
	LIST_INIT(&ec->maps);
	return (ec);
}

/* the connection went: its listeners (and their requests), its map list
 * (the mappings stay with the process) */
void
darwin_iosev_conn_close(struct darwin_iosev_conn *ec)
{
	struct iosev_listener *l;
	struct iosev_map *mp;

	sx_xlock(&iosev_sx);
	while ((l = LIST_FIRST(&ec->listeners)) != NULL)
		iosev_listener_free(l);
	sx_xunlock(&iosev_sx);
	while ((mp = LIST_FIRST(&ec->maps)) != NULL) {
		LIST_REMOVE(mp, link);
		free(mp, M_DARWIN_IOSEV);
	}
	free(ec, M_DARWIN_IOSEV);
}

int
darwin_iosev_method(struct darwin_iosev_conn *ec, struct iokit_call *c)
{
	struct iosev_listener *l;
	struct iosev_waiter *w;
	struct iosev *ev;
	vm_offset_t addr;
	uint32_t name;
	u_int i;
	int kr;

	switch (c->selector) {
	case IOSEV_M_CREATE:
		if (c->scalar_out_cnt < 2)
			return (kIOReturnBadArgument);
		ev = iosev_create(c->scalar_in_cnt > 0 ? c->scalar_in[0] : 0);
		if (ev == NULL)
			return (kIOReturnNoMemory);
		sx_xlock(&iosev_sx);
		kr = iosev_map(ec, ev, &addr);
		name = kr == kIOReturnSuccess ?
		    mach_dobj_copyout_send(ev->port) : 0;
		if (name == 0) {
			/* nobody holds it: it goes with its port */
			mach_dobj_port_destroy(ev->port);
			ev->port = NULL;
			iosev_rele(ev);
			sx_xunlock(&iosev_sx);
			return (kr != kIOReturnSuccess ? kr : kIOReturnNoMemory);
		}
		sx_xunlock(&iosev_sx);
		c->scalar_out[0] = name;
		c->scalar_out[1] = addr;
		c->scalar_out_cnt = 2;
		c->struct_out_size = 0;
		return (kIOReturnSuccess);
	case IOSEV_M_IMPORT:
		if (c->scalar_in_cnt < 1 || c->scalar_out_cnt < 4)
			return (kIOReturnBadArgument);
		sx_xlock(&iosev_sx);
		if ((ev = iosev_from_name(c->scalar_in[0])) == NULL) {
			sx_xunlock(&iosev_sx);
			return (kIOReturnNotFound);
		}
		kr = iosev_map(ec, ev, &addr);
		if (kr == kIOReturnSuccess) {
			c->scalar_out[0] = ev->id;
			c->scalar_out[1] = addr;
			c->scalar_out[2] = ev->id;	/* its global trace ID */
			c->scalar_out[3] = ev->options;
			c->scalar_out_cnt = 4;
			c->struct_out_size = 0;
		}
		sx_xunlock(&iosev_sx);
		return (kr);
	case IOSEV_M_NOTIFY:
		if (c->scalar_in_cnt < 5)
			return (kIOReturnBadArgument);
		w = malloc(sizeof(*w), M_DARWIN_IOSEV, M_WAITOK | M_ZERO);
		sx_xlock(&iosev_sx);
		ev = iosev_from_name(c->scalar_in[0]);
		l = iosev_listener_find(ec, c->scalar_in[1]);
		if (ev == NULL || l == NULL) {
			sx_xunlock(&iosev_sx);
			free(w, M_DARWIN_IOSEV);
			return (ev == NULL ? kIOReturnNotFound :
			    kIOReturnBadArgument);
		}
		w->ev = ev;
		w->l = l;
		w->evobj = c->scalar_in[2];
		w->block = c->scalar_in[3];
		w->value = c->scalar_in[4];
		ev->refs++;
		TAILQ_INSERT_TAIL(&ev->waiters, w, elink);
		LIST_INSERT_HEAD(&l->waiters, w, llink);
		if (*ev->value >= w->value)
			iosev_waiter_done(w, true);
		sx_xunlock(&iosev_sx);
		c->scalar_out_cnt = 0;
		c->struct_out_size = 0;
		return (kIOReturnSuccess);
	case IOSEV_M_ADD_LISTENER:
		if (c->wake == NULL || c->ref_cnt <= IOSEV_REF_REFCON)
			return (kIOReturnBadArgument);
		l = malloc(sizeof(*l), M_DARWIN_IOSEV, M_WAITOK | M_ZERO);
		for (i = 0; i < c->ref_cnt && i < IOSEV_REF_MAX; i++)
			l->ref[i] = c->ref[i];
		LIST_INIT(&l->waiters);
		l->wake = c->wake;
		c->wake = NULL;			/* the listener keeps the right */
		sx_xlock(&iosev_sx);
		LIST_INSERT_HEAD(&ec->listeners, l, link);
		sx_xunlock(&iosev_sx);
		c->scalar_out_cnt = 0;
		c->struct_out_size = 0;
		return (kIOReturnSuccess);
	case IOSEV_M_REMOVE_LISTENER:
		if (c->scalar_in_cnt < 1)
			return (kIOReturnBadArgument);
		sx_xlock(&iosev_sx);
		if ((l = iosev_listener_find(ec, c->scalar_in[0])) != NULL)
			iosev_listener_free(l);
		sx_xunlock(&iosev_sx);
		c->scalar_out_cnt = 0;
		c->struct_out_size = 0;
		return (l != NULL ? kIOReturnSuccess : kIOReturnNotFound);
	}
	return (-1);
}

int
darwin_iosev_trap(struct darwin_iosev_conn *ec __unused, uint32_t index,
    const uint64_t *args)
{
	struct iosev *ev;
	sbintime_t deadline;
	int error = 0, kr;

	if (index != IOSEV_T_SIGNAL && index != IOSEV_T_WAIT)
		return (-1);
	sx_xlock(&iosev_sx);
	if ((ev = iosev_from_name(args[0])) == NULL) {
		sx_xunlock(&iosev_sx);
		return (kIOReturnNotFound);
	}
	if (index == IOSEV_T_SIGNAL) {
		iosev_signal(ev, args[1]);
		sx_xunlock(&iosev_sx);
		return (kIOReturnSuccess);
	}
	/* wait for args[1], at most args[2] ms (more than a day: no limit) */
	ev->refs++;
	deadline = args[2] > IOSEV_WAIT_FOREVER_MS ? 0 :
	    getsbinuptime() + SBT_1MS * (sbintime_t)args[2];
	while (*ev->value < args[1] && error == 0) {
		sbintime_t now = getsbinuptime();
		int timo = 0;

		if (deadline != 0) {
			if (now >= deadline) {
				error = EWOULDBLOCK;
				break;
			}
			/* the ticks left, at least one (sbintime is 32.32 s) */
			timo = (int)MIN(((deadline - now) * hz) >> 32, INT_MAX - 1)
			    + 1;
		}
		error = sx_sleep(ev, &iosev_sx, PCATCH, "iosevw", timo);
		if (error == EWOULDBLOCK && deadline != 0 &&
		    getsbinuptime() < deadline)
			error = 0;	/* woke early: sleep the rest */
	}
	kr = *ev->value >= args[1] ? kIOReturnSuccess :
	    error == EWOULDBLOCK ? kIOReturnTimeout : kIOReturnAborted;
	iosev_rele(ev);
	sx_xunlock(&iosev_sx);
	return (kr);
}

/*
 * For the GPU (darwin_pvgpu.c), whose command buffers signal events and wait
 * for them: the event the caller's port name names, referenced, or NULL.
 * The command buffer keeps it until it is done, whatever becomes of the name.
 */
struct iosev *
darwin_iosev_hold(uint32_t name)
{
	struct iosev *ev;

	sx_xlock(&iosev_sx);
	if ((ev = iosev_from_name(name)) != NULL)
		ev->refs++;
	sx_xunlock(&iosev_sx);
	return (ev);
}

void
darwin_iosev_drop(struct iosev *ev)
{

	sx_xlock(&iosev_sx);
	iosev_rele(ev);
	sx_xunlock(&iosev_sx);
}

/* the GPU signals v; a value already past it stays */
void
darwin_iosev_gpu_signal(struct iosev *ev, uint64_t v)
{

	sx_xlock(&iosev_sx);
	if (v > *ev->value)
		iosev_signal(ev, v);
	sx_xunlock(&iosev_sx);
}

uint64_t
darwin_iosev_value(struct iosev *ev)
{

	return (*ev->value);
}

/* At unload, every connection closed: the ports go, and the events. */
void
darwin_iosev_fini(void)
{
	struct iosev *ev, *tev;

	sx_xlock(&iosev_sx);
	LIST_FOREACH_SAFE(ev, &iosevs, link, tev) {
		if (ev->port != NULL) {
			mach_dobj_port_destroy(ev->port);
			ev->port = NULL;
			iosev_rele(ev);
		}
	}
	if (!LIST_EMPTY(&iosevs))
		printf("darwin: IOSurfaceSharedEvent: events still held at "
		    "unload\n");
	sx_xunlock(&iosev_sx);
}
