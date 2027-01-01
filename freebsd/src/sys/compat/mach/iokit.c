/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * IOKit for Darwin programs: the I/O Registry and xnu's IOKit MIG interface
 * (subsystem 2800, osfmk/device/device.defs; the server stubs are
 * generated, iokit_server.c), which Apple's IOKit.framework speaks to the
 * main port host_get_io_main (mach_host 205) hands out.  Modeled on xnu's
 * iokit/Kernel/IOUserClient.cpp (the is_io_* routines) and
 * IORegistryEntry.cpp/IOService.cpp (planes, paths, matching).
 *
 * There are no drivers here.  The registry is a tree of entries that
 * darwin.ko builds when it loads (this Mac's platform expert, IOResources,
 * the power plane's IOPMrootDomain, ...), with libkern-style properties
 * (iokit_value.c).  Later it only adds and removes network interfaces as
 * FreeBSD's come and go (iokit_entry_detach), and no notification tells
 * anyone.
 *
 *  - Objects: registry entries, iterators, notifications and user-client
 *    connections, each with a kernel port (IKOT_IOKIT_OBJECT,
 *    IKOT_IOKIT_CONNECT).  An entry's port lives as long as the entry; the
 *    others are freed when their last send right goes (no-senders), as
 *    mach_fileport.c's.
 *  - Planes: IOService, IODeviceTree, IOPower; an entry has at most one
 *    parent in each, and may have a name of its own in each.  As in xnu,
 *    a path's "/" is the root's first child in the plane (the platform
 *    expert device, "device-tree", IORootParent), not the root.
 *  - Matching (IOService::passiveMatch) over the entries in the IOService
 *    plane: IOProviderClass, IONameMatch, IOPropertyMatch,
 *    IOPropertyExistsMatch, IOPathMatch, IOLocationMatch, IOParentMatch,
 *    IORegistryEntryID, IOResourceMatch; a key it doesn't know must equal
 *    the entry's property of that name (families compare their own keys
 *    that way).  IOMatchCategory, IOProbeScore and IOKitDebug are ignored.
 *  - Matching dictionaries and properties travel in libkern's binary
 *    serialization (the _bin routines; IOKit.framework uses them with an
 *    IOKit server version of 20140421 or later, and this one says xnu's,
 *    20210810).  The XML routines (the oldest interfaces) are
 *    kIOReturnUnsupported.
 *  - Notifications: a matching notification is an iterator over what
 *    matches now, and over what darwin.ko publishes later
 *    (iokit_entry_publish), for which its port gets xnu's message when
 *    the client has read all before it.  Terminations are not told, and
 *    interest notifications never fire.
 *  - User clients: IOServiceOpen on an entry with an IOUserClientClass
 *    property (xnu's default IOService::newUserClient) makes a connection of
 *    that class.  If darwin.ko gave the entry a user client
 *    (iokit_entry_set_userclient), its open makes the connection, and
 *    io_connect_method and io_connect_map_memory_into_task go to it;
 *    otherwise those are kIOReturnUnsupported.  A mapping (an object of
 *    darwin.ko's, mapped shared into the task's map) stays until the task
 *    unmaps it or exits, where xnu's would go with the connection.  When
 *    darwin.ko unloads, its connections are closed and later calls on them
 *    are kIOReturnNotOpen.
 *    Async methods go to it too, with the wake port and reference, and
 *    io_connect_method_var_output, whose object the method answers in
 *    the call (var_out) and which goes back in XML, as xnu's, out of line.
 *  - Routines for catalogue changes and property setting are
 *    kIOReturnUnsupported, as xnu's for a service or user client that
 *    doesn't implement them.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/mutex.h>
#include <sys/proc.h>
#include <sys/refcount.h>
#include <sys/sx.h>

#include <vm/vm.h>
#include <vm/vm_param.h>
#include <vm/pmap.h>
#include <vm/vm_kern.h>
#include <vm/vm_map.h>
#include <vm/vm_object.h>

#include <sys/mach/mach_types.h>
#include <sys/mach/mach_vm.h>
#include <sys/mach/ipc/ipc_kmsg.h>
#include <sys/mach/ipc/ipc_mqueue.h>
#include <sys/mach/thread.h>
#include <sys/mach/vm_statistics.h>
#include <sys/mach/kern_return.h>
#include <sys/mach/notify.h>
#include <sys/mach/mig_errors.h>
#include <sys/mach/ipc/ipc_port.h>
#include <sys/mach/ipc/ipc_object.h>
#include <sys/mach/ipc_kobject.h>
#include <sys/mach/iokit.h>
#include <sys/mach/iokit_server.h>

static MALLOC_DEFINE(M_IOKIT, "iokit", "Mach IOKit objects");

/* IOReturn.h: sys_iokit | sub_iokit_common | code */
#define	kIOReturnSuccess	KERN_SUCCESS
#define	kIOReturnError		0xe00002bc
#define	kIOReturnNoMemory	0xe00002bd
#define	kIOReturnBadArgument	0xe00002c2
#define	kIOReturnUnsupported	0xe00002c7
#define	kIOReturnNotPrivileged	0xe00002c1
#define	kIOReturnNoDevice	0xe00002c0
#define	kIOReturnNotFound	0xe00002f0
#define	kIOReturnVMError	0xe00002c8
#define	kIOReturnNotOpen	0xe00002cd
#define	kIOReturnIPCError	0xe00002bf
#define	kIOReturnNoResources	0xe00002be

#define	IOKIT_SERVER_VERSION	20210810	/* xnu device_types.h */

/* IORegistryIterator options (IOKitKeys.h) */
#define	kIORegistryIterateRecursively	0x00000001
#define	kIORegistryIterateParents	0x00000002

/* IOService::getState (IOService.h); 0x1 is kIOServiceInactiveState */
#define	kIOServiceRegisteredState	0x00000002
#define	kIOServiceMatchedState		0x00000004
#define	kIOServiceFirstPublishState	0x00000008
#define	kIOServiceFirstMatchState	0x00000010

static const char *const iokit_plane_names[IOKIT_NPLANES] = {
	"IOService", "IODeviceTree", "IOPower",
};

enum iokit_otype { IOK_ENTRY = 1, IOK_ITERATOR, IOK_NOTIFY, IOK_CONNECT };

struct iok_frame {
	struct iokit_object **list;	/* held entries */
	u_int		n, pos;
	struct iokit_object *parent;	/* whose children (held), or NULL */
};

#define	IOK_MAXFRAMES	64

struct iokit_object {
	int		type;
	u_int		refs;
	ipc_port_t	port;
	bool		armed;		/* no-senders requested */
	const char	*classes;	/* class chain, NUL-separated */
	union {
		struct {			/* IOK_ENTRY */
			uint64_t	id;
			char		name[128];
			char		location[128];
			char		*pname[IOKIT_NPLANES];
			struct iokit_value *props;
			struct iokit_object *parent[IOKIT_NPLANES];
			TAILQ_HEAD(, iokit_object) children[IOKIT_NPLANES];
			TAILQ_ENTRY(iokit_object) sibling[IOKIT_NPLANES];
			TAILQ_ENTRY(iokit_object) all;
			bool		live;	/* in the registry */
			bool		writable; /* iokit_entry_set_writable */
			const char	*hidekey; /* iokit_entry_hide_property */
			const char	*hidecomm;
			const struct iokit_uc_ops *ucops;
			void		*ucarg;
		} e;
		struct {			/* IOK_ITERATOR */
			struct mtx	mtx;
			int		plane;	/* registry iterator, or -1 */
			uint32_t	options;
			struct iokit_object *root;	/* held */
			struct iokit_object *last;	/* held */
			struct iok_frame f[IOK_MAXFRAMES];
			int		depth;	/* frames in use */
			bool		valid;
			ipc_port_t	wake;	/* notification's send right */
			/*
			 * A matching notification (match != NULL): what it
			 * waits for, the type and reference its message
			 * carries, and whether the client has read to the
			 * end since the last message (iokit_note_sx's list).
			 */
			struct iokit_value *match;
			uint32_t	ntype;
			uint64_t	nref[8];
			bool		narmed;
			TAILQ_ENTRY(iokit_object) nlink;
		} it;
		struct {			/* IOK_NOTIFY */
			ipc_port_t	wake;
		} n;
		struct {			/* IOK_CONNECT */
			struct iokit_object *service;	/* held */
			uint32_t	ctype;
			ipc_port_t	notify;
			/* darwin.ko's user client, under iokit_uc_sx */
			const struct iokit_uc_ops *ops;
			void		*priv;
			LIST_ENTRY(iokit_object) uclink;
			bool		hadops;	/* ops until closed */
		} c;
	};
};

static struct sx iokit_sx;		/* the registry's shape */
SX_SYSINIT(iokit_registry, &iokit_sx, "iokit registry");
static TAILQ_HEAD(, iokit_object) iokit_entries =
    TAILQ_HEAD_INITIALIZER(iokit_entries);
static struct iokit_object *iokit_root;
/*
 * darwin.ko's open connections: an open, a call or a close (its last
 * reference) holds this shared, darwin.ko's unload (iokit_registry_reset)
 * exclusive.  The list and a connection's ops are iokit_uc_mtx's too.
 */
static struct sx iokit_uc_sx;
SX_SYSINIT(iokit_uc, &iokit_uc_sx, "iokit user clients");
static struct mtx iokit_uc_mtx;
MTX_SYSINIT(iokit_uc_list, &iokit_uc_mtx, "iokit user client list", MTX_DEF);
static LIST_HEAD(, iokit_object) iokit_ucs = LIST_HEAD_INITIALIZER(iokit_ucs);
static uint64_t iokit_next_id = 0x100000100ULL;
static ipc_port_t iokit_main_port;
/* the matching notifications for services that are published later */
static struct sx iokit_note_sx;
SX_SYSINIT(iokit_notes, &iokit_note_sx, "iokit notifications");
static TAILQ_HEAD(, iokit_object) iokit_notes =
    TAILQ_HEAD_INITIALIZER(iokit_notes);

static void iokit_obj_free(struct iokit_object *o);
static void iok_uc_close(struct iokit_object *c);

/* ---- objects and their ports ---- */

static struct iokit_object *
iok_alloc(int type, const char *classes)
{
	struct iokit_object *o;
	int p;

	o = malloc(sizeof(*o), M_IOKIT, M_WAITOK | M_ZERO);
	o->type = type;
	o->classes = classes;
	refcount_init(&o->refs, 1);
	if (type == IOK_ENTRY)
		for (p = 0; p < IOKIT_NPLANES; p++)
			TAILQ_INIT(&o->e.children[p]);
	if (type == IOK_ITERATOR) {
		mtx_init(&o->it.mtx, "iokit iterator", NULL, MTX_DEF);
		o->it.plane = -1;
		o->it.valid = true;
	}
	o->port = ipc_port_alloc_kernel();
	if (o->port != IP_NULL)
		ipc_kobject_set(o->port, (ipc_kobject_t)o,
		    type == IOK_CONNECT ? IKOT_IOKIT_CONNECT :
		    IKOT_IOKIT_OBJECT);
	return (o);
}

static struct iokit_object *
iok_hold(struct iokit_object *o)
{

	if (o != NULL)
		refcount_acquire(&o->refs);
	return (o);
}

static void
iok_rele(struct iokit_object *o)
{

	if (o != NULL && refcount_release(&o->refs))
		iokit_obj_free(o);
}

/* The port's kobject gone: no more lookups, rights become dead names. */
static void
iok_port_drop(struct iokit_object *o)
{
	ipc_port_t port = o->port;

	if (port == IP_NULL)
		return;
	o->port = IP_NULL;
	ipc_kobject_set(port, IKO_NULL, IKOT_NONE);
	ipc_port_dealloc_kernel(port);
}

static void
iok_frames_clear(struct iokit_object *it)
{
	struct iok_frame *f;
	u_int i;

	while (it->it.depth > 0) {
		f = &it->it.f[--it->it.depth];
		for (i = 0; i < f->n; i++)
			iok_rele(f->list[i]);
		free(f->list, M_IOKIT);
		iok_rele(f->parent);
		memset(f, 0, sizeof(*f));
	}
}

static void
iokit_obj_free(struct iokit_object *o)
{
	int p;

	/*
	 * A matching notification leaves the list first: a publisher, which
	 * has the list's lock, may be looking at it and its port.
	 */
	if (o->type == IOK_ITERATOR && o->it.match != NULL) {
		sx_xlock(&iokit_note_sx);
		TAILQ_REMOVE(&iokit_notes, o, it.nlink);
		sx_xunlock(&iokit_note_sx);
	}
	iok_port_drop(o);
	switch (o->type) {
	case IOK_ENTRY:
		iokit_value_rele(o->e.props);
		for (p = 0; p < IOKIT_NPLANES; p++)
			free(o->e.pname[p], M_IOKIT);
		break;
	case IOK_ITERATOR:
		if (o->it.match != NULL)
			iokit_value_rele(o->it.match);
		iok_frames_clear(o);
		iok_rele(o->it.root);
		iok_rele(o->it.last);
		if (o->it.wake != IP_NULL)
			ipc_port_release_send(o->it.wake);
		mtx_destroy(&o->it.mtx);
		break;
	case IOK_NOTIFY:
		if (o->n.wake != IP_NULL)
			ipc_port_release_send(o->n.wake);
		break;
	case IOK_CONNECT:
		iok_uc_close(o);
		iok_rele(o->c.service);
		if (o->c.notify != IP_NULL)
			ipc_port_release_send(o->c.notify);
		/* is_io_service_open_extended's class chain */
		free(__DECONST(char *, o->classes), M_IOKIT);
		break;
	}
	free(o, M_IOKIT);
}

/*
 * A send right to o's port, for a reply; consumes the caller's reference
 * (the generated server's outtran).  An entry's port lives with the entry;
 * any other object's port holds a reference until it has no senders.
 */
static mach_port_t
iok_make_port(struct iokit_object *o)
{
	ipc_port_t port, send, notify, previous;
	bool arm = false;

	if (o == NULL)
		return (MACH_PORT_NULL);
	port = o->port;
	if (port == IP_NULL) {
		iok_rele(o);
		return (MACH_PORT_NULL);
	}
	send = ipc_port_make_send(port);
	if (o->type != IOK_ENTRY && !o->armed) {
		o->armed = arm = true;
		iok_hold(o);		/* the port's */
	}
	if (arm) {
		notify = ipc_port_make_sonce(port);
		ip_lock(port);
		ipc_port_nsrequest(port, port->ip_mscount, notify, &previous);
	}
	iok_rele(o);
	return ((mach_port_t)send);
}

static struct iokit_object *
iok_lookup(mach_port_t name, int kotype)
{
	ipc_port_t port = (ipc_port_t)name;
	struct iokit_object *o = NULL;

	if (!IP_VALID(port))
		return (NULL);
	ip_lock(port);
	if (ip_active(port) && ip_kotype(port) == kotype &&
	    (o = (struct iokit_object *)port->ip_kobject) != NULL)
		iok_hold(o);
	ip_unlock(port);
	return (o);
}

io_object_t
iokit_lookup_object_port(mach_port_t port)
{

	return (iok_lookup(port, IKOT_IOKIT_OBJECT));
}

mach_port_t
iokit_make_object_port(io_object_t obj)
{

	return (iok_make_port(obj));
}

void
iokit_remove_reference(io_object_t obj)
{

	iok_rele(obj);
}

io_connect_t
iokit_lookup_connect_port(mach_port_t port)
{

	return (iok_lookup(port, IKOT_IOKIT_CONNECT));
}

mach_port_t
iokit_make_connect_port(io_connect_t obj)
{

	return (iok_make_port(obj));
}

void
iokit_remove_connect_reference(io_connect_t obj)
{

	iok_rele(obj);
}

/* No senders left on an iterator's, notification's or connection's port. */
boolean_t
iokit_notify(mach_msg_header_t *msg)
{
	ipc_port_t port = (ipc_port_t)msg->msgh_remote_port;
	struct iokit_object *o;

	if (msg->msgh_id != MACH_NOTIFY_NO_SENDERS)
		return (FALSE);
	ip_lock(port);
	if (!ip_active(port) || (ip_kotype(port) != IKOT_IOKIT_OBJECT &&
	    ip_kotype(port) != IKOT_IOKIT_CONNECT) ||
	    (o = (struct iokit_object *)port->ip_kobject) == NULL ||
	    o->type == IOK_ENTRY) {
		ip_unlock(port);
		return (TRUE);
	}
	ip_unlock(port);
	iok_port_drop(o);
	iok_rele(o);		/* the port's */
	return (TRUE);
}

static bool
iok_is_main(mach_port_t port)
{

	return ((ipc_port_t)port == iokit_main_port &&
	    iokit_main_port != IP_NULL);
}

/* ---- classes ---- */

static const char *
iok_class(const struct iokit_object *o)
{

	switch (o->type) {
	case IOK_ENTRY:
		return (o->classes);
	case IOK_ITERATOR:
		return (o->it.wake != IP_NULL ? "IOServiceUserNotification" :
		    "IOUserIterator");
	case IOK_NOTIFY:
		return ("IOServiceMessageUserNotification");
	case IOK_CONNECT:
		return (o->classes);
	}
	return ("OSObject");
}

static bool
iok_conforms(const struct iokit_object *o, const char *name)
{
	const char *c;

	if (o->type != IOK_ENTRY && o->type != IOK_CONNECT)
		return (strcmp(iok_class(o), name) == 0 ||
		    strcmp(name, "OSObject") == 0 ||
		    (o->type == IOK_ITERATOR &&
		    strcmp(name, "OSIterator") == 0));
	for (c = o->classes; *c != '\0'; c += strlen(c) + 1)
		if (strcmp(c, name) == 0)
			return (true);
	return (strcmp(name, "OSObject") == 0);
}

/*
 * Superclasses of the classes the registry has, for
 * io_object_get_superclass: each chain as darwin.ko gave it.
 */
static const char *
iok_superclass(const char *name)
{
	struct iokit_object *e;
	const char *c, *n;

	sx_assert(&iokit_sx, SA_LOCKED);
	TAILQ_FOREACH(e, &iokit_entries, e.all)
		for (c = e->classes; *c != '\0'; c = n) {
			n = c + strlen(c) + 1;
			if (strcmp(c, name) == 0)
				return (*n != '\0' ? n : "OSObject");
		}
	if (strcmp(name, "IORegistryEntry") == 0)
		return ("OSObject");
	return (NULL);
}

/* ---- the registry (darwin.ko builds it) ---- */

struct iokit_object *
iokit_registry_root(void)
{

	return (iokit_root);
}

struct iokit_object *
iokit_entry_create(const char *classes, const char *name)
{
	struct iokit_object *e;

	e = iok_alloc(IOK_ENTRY, classes);
	strlcpy(e->e.name, name, sizeof(e->e.name));
	e->e.props = iokit_value_dict();
	sx_xlock(&iokit_sx);
	e->e.id = iokit_next_id++;
	e->e.live = true;
	TAILQ_INSERT_TAIL(&iokit_entries, e, e.all);
	sx_xunlock(&iokit_sx);
	return (e);
}

void
iokit_entry_attach(struct iokit_object *child, struct iokit_object *parent,
    int plane)
{

	if (plane < 0 || plane >= IOKIT_NPLANES)
		return;
	sx_xlock(&iokit_sx);
	if (child->e.parent[plane] == NULL) {
		child->e.parent[plane] = parent;
		TAILQ_INSERT_TAIL(&parent->e.children[plane], child,
		    e.sibling[plane]);
	}
	sx_xunlock(&iokit_sx);
}

uint64_t
iokit_entry_id(const struct iokit_object *e)
{

	return (e->e.id);	/* set once, when the entry was made */
}

void
iokit_entry_set_location(struct iokit_object *e, const char *loc)
{

	sx_xlock(&iokit_sx);
	strlcpy(e->e.location, loc, sizeof(e->e.location));
	sx_xunlock(&iokit_sx);
}

void
iokit_entry_set_plane_name(struct iokit_object *e, int plane,
    const char *name)
{
	char *n;

	if (plane < 0 || plane >= IOKIT_NPLANES)
		return;
	n = malloc(strlen(name) + 1, M_IOKIT, M_WAITOK);
	strcpy(n, name);
	sx_xlock(&iokit_sx);
	free(e->e.pname[plane], M_IOKIT);
	e->e.pname[plane] = n;
	sx_xunlock(&iokit_sx);
}

void
iokit_entry_set_property(struct iokit_object *e, const char *key,
    struct iokit_value *v)
{

	sx_xlock(&iokit_sx);
	iokit_value_dict_set(e->e.props, key, v);
	sx_xunlock(&iokit_sx);
}

void
iokit_entry_hide_property(struct iokit_object *e, const char *key,
    const char *comm)
{

	sx_xlock(&iokit_sx);
	e->e.hidekey = key;
	e->e.hidecomm = comm;
	sx_xunlock(&iokit_sx);
}

/* Is one of e's properties hidden from the calling program? */
static bool
iok_hides(const struct iokit_object *e)
{

	return (e->e.hidekey != NULL &&
	    strcmp(curproc->p_comm, e->e.hidecomm) == 0);
}

/* e's property key as the calling program sees it, or NULL; not held. */
static struct iokit_value *
iok_property(const struct iokit_object *e, const char *key)
{

	if (iok_hides(e) && strcmp(key, e->e.hidekey) == 0)
		return (NULL);
	return (iokit_value_dict_get(e->e.props, key));
}

void
iokit_entry_set_writable(struct iokit_object *e)
{

	KASSERT(!e->e.live, ("iokit_entry_set_writable: %s is live",
	    e->e.name));
	e->e.writable = true;
}

/* e leaves its parents and goes on gone, then everything below it does. */
static void
iok_entry_unlink(struct iokit_object *e, void *gonep)
{
	TAILQ_HEAD(, iokit_object) *gone = gonep;
	struct iokit_object *c;
	int p;

	sx_assert(&iokit_sx, SA_XLOCKED);
	if (!e->e.live || e == iokit_root)
		return;
	e->e.live = false;
	TAILQ_REMOVE(&iokit_entries, e, e.all);
	TAILQ_INSERT_TAIL(gone, e, e.all);
	for (p = 0; p < IOKIT_NPLANES; p++)
		if (e->e.parent[p] != NULL) {
			TAILQ_REMOVE(&e->e.parent[p]->e.children[p], e,
			    e.sibling[p]);
			e->e.parent[p] = NULL;
		}
	for (p = 0; p < IOKIT_NPLANES; p++)
		while ((c = TAILQ_FIRST(&e->e.children[p])) != NULL)
			iok_entry_unlink(c, gone);
}

void
iokit_entry_set_userclient(struct iokit_object *e, const char *cls,
    const struct iokit_uc_ops *ops, void *arg)
{

	KASSERT(!e->e.live, ("iokit_entry_set_userclient: %s is live",
	    e->e.name));
	e->e.ucops = ops;
	e->e.ucarg = arg;
	iokit_entry_set_property(e, "IOUserClientClass",
	    iokit_value_string(cls));
}

/*
 * c's user client is gone: darwin.ko's close, once.  c's last reference
 * went, and a call holds one, so no call to it is running: the lock is
 * taken shared, as a call does, for darwin.ko's code to stay while the
 * close runs (iokit_registry_reset); the list and c's ops are
 * iokit_uc_mtx's, which iokit_registry_reset takes too.
 *
 * It was taken exclusive, and so waited for every call to any user
 * client: a call can sleep (pvgpu's compute pipeline waits up to 10 s
 * for its host), and the sx lock then held back each new call behind the
 * waiting close, the host's own among them, so nothing moved until that
 * call gave up (WindowServer's start, 10 s at a time, 2026-12-19).
 */
static void
iok_uc_close(struct iokit_object *c)
{
	const struct iokit_uc_ops *ops;
	void *priv;

	if (c->c.ops == NULL)	/* only iokit_registry_reset clears it */
		return;
	sx_slock(&iokit_uc_sx);
	mtx_lock(&iokit_uc_mtx);
	ops = c->c.ops;
	priv = c->c.priv;
	if (ops != NULL) {
		LIST_REMOVE(c, c.uclink);
		c->c.ops = NULL;
		c->c.priv = NULL;
	}
	mtx_unlock(&iokit_uc_mtx);
	if (ops != NULL && ops->close != NULL)
		ops->close(priv);
	sx_sunlock(&iokit_uc_sx);
}

/*
 * e and the entries below it, in every plane, leave the registry as
 * iokit_registry_reset's do (xnu's terminate of a service and its
 * clients); the caller's pointer to e is no longer good.
 */
void
iokit_entry_detach(struct iokit_object *e)
{
	TAILQ_HEAD(, iokit_object) gone = TAILQ_HEAD_INITIALIZER(gone);
	struct iokit_object *n;

	sx_xlock(&iokit_sx);
	iok_entry_unlink(e, &gone);
	sx_xunlock(&iokit_sx);
	TAILQ_FOREACH_SAFE(e, &gone, e.all, n) {
		iok_port_drop(e);
		iok_rele(e);
	}
}

/*
 * Every entry but the root leaves the registry: its port goes (rights to
 * it become dead names) and the registry's reference with it; an iterator
 * or connection still holding one keeps it until it goes too.
 */
void
iokit_registry_reset(void)
{
	TAILQ_HEAD(, iokit_object) gone = TAILQ_HEAD_INITIALIZER(gone);
	struct iokit_object *e, *n;
	int p;

	/* darwin.ko's user clients go first: their code is leaving */
	sx_xlock(&iokit_uc_sx);
	mtx_lock(&iokit_uc_mtx);
	while ((e = LIST_FIRST(&iokit_ucs)) != NULL) {
		const struct iokit_uc_ops *ops = e->c.ops;
		void *priv = e->c.priv;

		LIST_REMOVE(e, c.uclink);
		e->c.ops = NULL;
		e->c.priv = NULL;
		mtx_unlock(&iokit_uc_mtx);
		if (ops->close != NULL)
			ops->close(priv);
		mtx_lock(&iokit_uc_mtx);
	}
	mtx_unlock(&iokit_uc_mtx);
	sx_xunlock(&iokit_uc_sx);

	sx_xlock(&iokit_sx);
	TAILQ_FOREACH_SAFE(e, &iokit_entries, e.all, n) {
		if (e == iokit_root)
			continue;
		e->e.ucops = NULL;
		e->e.ucarg = NULL;
		TAILQ_REMOVE(&iokit_entries, e, e.all);
		TAILQ_INSERT_TAIL(&gone, e, e.all);
		e->e.live = false;
		for (p = 0; p < IOKIT_NPLANES; p++)
			e->e.parent[p] = NULL;
	}
	for (p = 0; p < IOKIT_NPLANES; p++)
		TAILQ_INIT(&iokit_root->e.children[p]);
	TAILQ_FOREACH(e, &gone, e.all)
		for (p = 0; p < IOKIT_NPLANES; p++)
			TAILQ_INIT(&e->e.children[p]);
	sx_xunlock(&iokit_sx);
	TAILQ_FOREACH_SAFE(e, &gone, e.all, n) {
		iok_port_drop(e);
		iok_rele(e);
	}
}

static int
iok_plane(const char *name)
{
	int p;

	for (p = 0; p < IOKIT_NPLANES; p++)
		if (strcmp(name, iokit_plane_names[p]) == 0)
			return (p);
	return (-1);
}

static bool
iok_in_plane(const struct iokit_object *e, int plane)
{

	return (e == iokit_root || e->e.parent[plane] != NULL);
}

static const char *
iok_name(const struct iokit_object *e, int plane)
{

	if (plane >= 0 && e->e.pname[plane] != NULL)
		return (e->e.pname[plane]);
	return (e->e.name);
}

/* An entry is a service if it is in the IOService plane (not the root). */
static bool
iok_is_service(const struct iokit_object *e)
{

	return (e->type == IOK_ENTRY && e != iokit_root &&
	    e->e.parent[IOKIT_PLANE_SERVICE] != NULL);
}

/*
 * What "plane:/" names: the root's first child in the plane (xnu's
 * gRegistryRoot->getChildEntry(plane)), so IOService paths start below the
 * platform expert device and IODeviceTree paths below "device-tree".
 */
static struct iokit_object *
iok_plane_top(int plane)
{

	sx_assert(&iokit_sx, SA_LOCKED);
	return (TAILQ_FIRST(&iokit_root->e.children[plane]));
}

/*
 * plane:/a/b@loc, from below the plane's top entry (IORegistryEntry::
 * getPath), or ENOENT if e isn't in it, ENAMETOOLONG
 */
static int
iok_path(const struct iokit_object *e, int plane, char *buf, size_t size)
{
	const struct iokit_object *chain[64], *top;
	int n = 0, i;
	size_t len;

	sx_assert(&iokit_sx, SA_LOCKED);
	if (!iok_in_plane(e, plane))
		return (ENOENT);
	top = iok_plane_top(plane);
	for (; e != NULL && e != iokit_root && e != top && n < 64;
	    e = e->e.parent[plane])
		chain[n++] = e;
	len = strlcpy(buf, iokit_plane_names[plane], size);
	len = strlcat(buf, ":", size);
	if (n == 0)
		len = strlcat(buf, "/", size);
	for (i = n - 1; i >= 0; i--) {
		len = strlcat(buf, "/", size);
		len = strlcat(buf, iok_name(chain[i], plane), size);
		if (chain[i]->e.location[0] != '\0') {
			len = strlcat(buf, "@", size);
			len = strlcat(buf, chain[i]->e.location, size);
		}
	}
	return (len >= size ? ENAMETOOLONG : 0);
}

/*
 * The entry a path names, held, or NULL (IORegistryEntry::fromPath): an
 * absolute path, from the plane's top entry.  There are no aliases (the
 * device tree's /aliases), so a path not starting with '/' names nothing.
 */
static struct iokit_object *
iok_from_path(const char *path)
{
	struct iokit_object *e, *c;
	char comp[256], *at;
	const char *p, *s;
	size_t n;
	int plane;

	if ((s = strchr(path, ':')) == NULL)
		return (NULL);
	n = s - path;
	if (n >= sizeof(comp))
		return (NULL);
	memcpy(comp, path, n);
	comp[n] = '\0';
	if ((plane = iok_plane(comp)) < 0)
		return (NULL);
	p = s + 1;
	if (*p != '/')
		return (NULL);
	sx_slock(&iokit_sx);
	e = iok_plane_top(plane);
	while (e != NULL && *p != '\0') {
		while (*p == '/')
			p++;
		if (*p == '\0')
			break;
		for (n = 0; p[n] != '\0' && p[n] != '/'; n++)
			;
		if (n >= sizeof(comp)) {
			e = NULL;
			break;
		}
		memcpy(comp, p, n);
		comp[n] = '\0';
		p += n;
		if ((at = strchr(comp, '@')) != NULL)
			*at++ = '\0';
		TAILQ_FOREACH(c, &e->e.children[plane], e.sibling[plane])
			if (strcmp(iok_name(c, plane), comp) == 0 &&
			    (at == NULL || strcmp(c->e.location, at) == 0))
				break;
		e = c;
	}
	iok_hold(e);
	sx_sunlock(&iokit_sx);
	return (e);
}

/* ---- matching (IOService::passiveMatch) ---- */

static bool iok_match(struct iokit_object *e, const struct iokit_value *m);

static bool
iok_name_match(const struct iokit_object *e, const struct iokit_value *v)
{
	const struct iokit_value *compat;
	const char *s, *t;
	uint32_t i, off;

	if (v->type == IOV_ARRAY || v->type == IOV_SET) {
		for (i = 0; i < v->count; i++)
			if (iok_name_match(e, v->items[i]))
				return (true);
		return (false);
	}
	if ((s = iokit_value_cstr(v)) == NULL)
		return (false);
	if (strcmp(s, e->e.name) == 0)
		return (true);
	/* the device tree's "compatible": NUL-separated strings */
	compat = iokit_value_dict_get(e->e.props, "compatible");
	if (compat != NULL && compat->type == IOV_DATA)
		for (off = 0; off < compat->count; off += strlen(t) + 1) {
			t = (const char *)compat->data + off;
			if (strnlen(t, compat->count - off) == compat->count -
			    off)
				break;
			if (strcmp(s, t) == 0)
				return (true);
		}
	return (false);
}

static bool
iok_prop_match(const struct iokit_object *e, const struct iokit_value *v)
{
	uint32_t i;

	if (v->type == IOV_ARRAY || v->type == IOV_SET) {
		for (i = 0; i < v->count; i++)
			if (iok_prop_match(e, v->items[i]))
				return (true);
		return (false);
	}
	if (v->type != IOV_DICT)
		return (false);
	for (i = 0; i < v->count; i++)
		if (!iokit_value_equal(v->items[2 * i + 1],
		    iokit_value_dict_get(e->e.props, v->items[2 * i]->str)))
			return (false);
	return (true);
}

static bool
iok_exists_match(const struct iokit_object *e, const struct iokit_value *v)
{
	uint32_t i;

	if (v->type == IOV_ARRAY || v->type == IOV_SET) {
		for (i = 0; i < v->count; i++)
			if (!iok_exists_match(e, v->items[i]))
				return (false);
		return (true);
	}
	return (iokit_value_cstr(v) != NULL &&
	    iokit_value_dict_get(e->e.props, v->str) != NULL);
}

static bool
iok_match(struct iokit_object *e, const struct iokit_value *m)
{
	const struct iokit_value *v;
	struct iokit_object *p, *res;
	const char *k, *s;
	char path[512];
	uint32_t i;

	if (m == NULL || m->type != IOV_DICT)
		return (false);
	for (i = 0; i < m->count; i++) {
		k = m->items[2 * i]->str;
		v = m->items[2 * i + 1];
		if (strcmp(k, "IOProviderClass") == 0) {
			if ((s = iokit_value_cstr(v)) == NULL ||
			    !iok_conforms(e, s))
				return (false);
		} else if (strcmp(k, "IONameMatch") == 0) {
			if (!iok_name_match(e, v))
				return (false);
		} else if (strcmp(k, "IOPropertyMatch") == 0) {
			if (!iok_prop_match(e, v))
				return (false);
		} else if (strcmp(k, "IOPropertyExistsMatch") == 0) {
			if (!iok_exists_match(e, v))
				return (false);
		} else if (strcmp(k, "IOPathMatch") == 0) {
			if ((s = iokit_value_cstr(v)) == NULL)
				return (false);
			if (iok_path(e, IOKIT_PLANE_SERVICE, path,
			    sizeof(path)) != 0 && iok_path(e,
			    IOKIT_PLANE_DEVICETREE, path, sizeof(path)) != 0)
				return (false);
			if (strcmp(s, path) != 0)
				return (false);
		} else if (strcmp(k, "IOLocationMatch") == 0) {
			if ((s = iokit_value_cstr(v)) == NULL ||
			    strcmp(s, e->e.location) != 0)
				return (false);
		} else if (strcmp(k, "IORegistryEntryID") == 0) {
			if (v->type != IOV_NUMBER || v->num != e->e.id)
				return (false);
		} else if (strcmp(k, "IOParentMatch") == 0) {
			for (p = e->e.parent[IOKIT_PLANE_SERVICE];
			    p != NULL && p != iokit_root;
			    p = p->e.parent[IOKIT_PLANE_SERVICE])
				if (iok_match(p, v))
					break;
			if (p == NULL || p == iokit_root)
				return (false);
		} else if (strcmp(k, "IOResourceMatch") == 0) {
			if ((s = iokit_value_cstr(v)) == NULL)
				return (false);
			TAILQ_FOREACH(res, &iokit_entries, e.all)
				if (strcmp(res->e.name, "IOResources") == 0)
					break;
			if (res == NULL ||
			    iokit_value_dict_get(res->e.props, s) == NULL)
				return (false);
		} else if (strcmp(k, "IOMatchCategory") == 0 ||
		    strcmp(k, "IOProbeScore") == 0 ||
		    strcmp(k, "IOKitDebug") == 0 ||
		    strcmp(k, "IOMatchedPersonality") == 0) {
			continue;
		} else if (!iokit_value_equal(v,
		    iokit_value_dict_get(e->e.props, k)))
			return (false);
	}
	return (true);
}

/* ---- iterators ---- */

static struct iokit_object *
iok_iterator(struct iokit_object **list, u_int n)
{
	struct iokit_object *it;

	it = iok_alloc(IOK_ITERATOR, NULL);
	it->it.f[0].list = list;
	it->it.f[0].n = n;
	it->it.depth = 1;
	return (it);
}

/* The services matching m, held, in registry order. */
static int
iok_matching(const struct iokit_value *m, struct iokit_object ***listp,
    u_int *np, bool first)
{
	struct iokit_object *e, **list;
	u_int n = 0, cap = 0;

	list = NULL;
	sx_slock(&iokit_sx);
	TAILQ_FOREACH(e, &iokit_entries, e.all) {
		if (!iok_is_service(e) || !iok_match(e, m))
			continue;
		if (n == cap) {
			struct iokit_object **nl;

			cap = MAX(16, 2 * cap);
			nl = malloc(cap * sizeof(*nl), M_IOKIT, M_WAITOK);
			if (list != NULL) {
				memcpy(nl, list, n * sizeof(*nl));
				free(list, M_IOKIT);
			}
			list = nl;
		}
		list[n++] = iok_hold(e);
		if (first)
			break;
	}
	sx_sunlock(&iokit_sx);
	*listp = list;
	*np = n;
	return (0);
}

/* Children (or parents) of e in plane, held. */
static void
iok_frame_fill(struct iok_frame *f, struct iokit_object *e, int plane,
    bool parents)
{
	struct iokit_object *c;
	u_int n = 0;

	sx_assert(&iokit_sx, SA_LOCKED);
	f->parent = iok_hold(e);
	f->pos = 0;
	if (parents) {
		f->list = malloc(sizeof(*f->list), M_IOKIT, M_WAITOK);
		if (e->e.parent[plane] != NULL)
			f->list[n++] = iok_hold(e->e.parent[plane]);
		f->n = n;
		return;
	}
	TAILQ_FOREACH(c, &e->e.children[plane], e.sibling[plane])
		n++;
	f->list = malloc(MAX(n, 1) * sizeof(*f->list), M_IOKIT, M_WAITOK);
	n = 0;
	TAILQ_FOREACH(c, &e->e.children[plane], e.sibling[plane])
		f->list[n++] = iok_hold(c);
	f->n = n;
}

static struct iokit_object *
iok_registry_iterator(struct iokit_object *root, int plane, uint32_t options)
{
	struct iokit_object *it;

	it = iok_alloc(IOK_ITERATOR, NULL);
	it->it.plane = plane;
	it->it.options = options;
	it->it.root = iok_hold(root);
	sx_slock(&iokit_sx);
	iok_frame_fill(&it->it.f[0], root, plane,
	    (options & kIORegistryIterateParents) != 0);
	sx_sunlock(&iokit_sx);
	it->it.depth = 1;
	return (it);
}

/* The next object, held, or NULL at the end. */
static struct iokit_object *
iok_next(struct iokit_object *it)
{
	struct iokit_object *o = NULL, *last;
	struct iok_frame *f, nf;
	bool recursive, parents;

	recursive = (it->it.options & kIORegistryIterateRecursively) != 0;
	parents = (it->it.options & kIORegistryIterateParents) != 0;
	mtx_lock(&it->it.mtx);
	if (recursive && it->it.plane >= 0 && (last = it->it.last) != NULL &&
	    it->it.depth < IOK_MAXFRAMES) {
		/* descend into what was returned last */
		mtx_unlock(&it->it.mtx);
		memset(&nf, 0, sizeof(nf));
		sx_slock(&iokit_sx);
		iok_frame_fill(&nf, last, it->it.plane, parents);
		sx_sunlock(&iokit_sx);
		mtx_lock(&it->it.mtx);
		if (nf.n > 0 && it->it.last == last &&
		    it->it.depth < IOK_MAXFRAMES)
			it->it.f[it->it.depth++] = nf;
		else {
			mtx_unlock(&it->it.mtx);
			while (nf.n > 0)
				iok_rele(nf.list[--nf.n]);
			free(nf.list, M_IOKIT);
			iok_rele(nf.parent);
			mtx_lock(&it->it.mtx);
		}
	}
	while (it->it.depth > 0) {
		f = &it->it.f[it->it.depth - 1];
		if (f->pos < f->n) {
			o = iok_hold(f->list[f->pos++]);
			break;
		}
		if (!recursive || it->it.depth == 1)
			break;
		/* this level is done: back up */
		it->it.depth--;
		mtx_unlock(&it->it.mtx);
		while (f->n > 0)
			iok_rele(f->list[--f->n]);
		free(f->list, M_IOKIT);
		iok_rele(f->parent);
		mtx_lock(&it->it.mtx);
		memset(f, 0, sizeof(*f));
	}
	last = it->it.last;
	it->it.last = iok_hold(o);
	mtx_unlock(&it->it.mtx);
	iok_rele(last);
	return (o);
}

/* ---- the routines (is_io_*) ---- */

#define	CHECK_ENTRY(o)	do {						\
	if ((o) == NULL || (o)->type != IOK_ENTRY)			\
		return (kIOReturnBadArgument);				\
} while (0)

#define	CHECK_MAIN(p)	do {						\
	if (!iok_is_main(p))						\
		return (kIOReturnNotPrivileged);			\
} while (0)

/* An OOL reply buffer (an M_MACH_VM one, taken). */
static kern_return_t
iok_ool_out(char *buf, size_t len, io_buf_ptr_t *outp,
    mach_msg_type_number_t *cntp)
{
	vm_map_copy_t copy;

	if (vm_map_copyin(kernel_map, (vm_offset_t)buf, len, FALSE,
	    &copy) != KERN_SUCCESS)
		return (kIOReturnNoMemory);
	*outp = (io_buf_ptr_t)copy;
	*cntp = len;
	return (kIOReturnSuccess);
}

/* An OOL request buffer: its bytes (a kernel buffer copy). */
static void *
iok_ool_in(io_buf_ptr_t data, mach_msg_type_number_t cnt, size_t *lenp)
{
	vm_map_copy_t copy = (vm_map_copy_t)data;

	if (copy == NULL || copy->type != VM_MAP_COPY_KERNEL_BUFFER ||
	    copy->size < cnt)
		return (NULL);
	*lenp = cnt;
	return ((void *)copy->cpy_kdata);
}

static void
iok_ool_done(io_buf_ptr_t data)
{

	if (data != NULL)
		vm_map_copy_discard((vm_map_copy_t)data);
}

kern_return_t
is_io_object_get_class(io_object_t object, io_name_t className)
{

	if (object == NULL)
		return (kIOReturnBadArgument);
	strlcpy(className, iok_class(object), sizeof(io_name_t));
	return (kIOReturnSuccess);
}

kern_return_t
is_io_object_get_superclass(mach_port_t main_port, io_name_t obj_name,
    io_name_t class_name)
{
	const char *s;

	CHECK_MAIN(main_port);
	sx_slock(&iokit_sx);
	s = iok_superclass(obj_name);
	if (s != NULL)
		strlcpy(class_name, s, sizeof(io_name_t));
	sx_sunlock(&iokit_sx);
	return (s != NULL ? kIOReturnSuccess : kIOReturnNotFound);
}

kern_return_t
is_io_object_get_bundle_identifier(mach_port_t main_port, io_name_t obj_name,
    io_name_t class_name)
{
	const char *s;

	CHECK_MAIN(main_port);
	sx_slock(&iokit_sx);
	s = iok_superclass(obj_name);
	sx_sunlock(&iokit_sx);
	if (s == NULL)
		return (kIOReturnNotFound);
	strlcpy(class_name, "com.apple.kernel", sizeof(io_name_t));
	return (kIOReturnSuccess);
}

kern_return_t
is_io_object_conforms_to(io_object_t object, io_name_t className,
    boolean_t *conforms)
{

	if (object == NULL)
		return (kIOReturnBadArgument);
	*conforms = iok_conforms(object, className);
	return (kIOReturnSuccess);
}

kern_return_t
is_io_object_get_retain_count(io_object_t object, uint32_t *retainCount)
{

	if (object == NULL)
		return (kIOReturnBadArgument);
	*retainCount = object->refs;
	return (kIOReturnSuccess);
}

kern_return_t
is_io_iterator_next(io_object_t iterator, io_object_t *object)
{
	struct iokit_object *o;

	if (iterator == NULL || iterator->type != IOK_ITERATOR)
		return (kIOReturnBadArgument);
	if ((o = iok_next(iterator)) == NULL) {
		/* read to the end: the next arrival sends a message again
		   (IOServiceUserNotification::getNextObject's armed) */
		if (iterator->it.match != NULL) {
			mtx_lock(&iterator->it.mtx);
			iterator->it.narmed = iterator->it.f[0].pos >=
			    iterator->it.f[0].n;
			mtx_unlock(&iterator->it.mtx);
		}
		return (kIOReturnNoDevice);
	}
	*object = o;
	return (kIOReturnSuccess);
}

kern_return_t
is_io_iterator_reset(io_object_t iterator)
{
	struct iokit_object *it = iterator, *last;
	struct iok_frame *f;
	u_int i;

	if (it == NULL || it->type != IOK_ITERATOR)
		return (kIOReturnBadArgument);
	mtx_lock(&it->it.mtx);
	/* back to the first level, from its start */
	while (it->it.depth > 1) {
		f = &it->it.f[--it->it.depth];
		mtx_unlock(&it->it.mtx);
		for (i = 0; i < f->n; i++)
			iok_rele(f->list[i]);
		free(f->list, M_IOKIT);
		iok_rele(f->parent);
		mtx_lock(&it->it.mtx);
		memset(f, 0, sizeof(*f));
	}
	if (it->it.depth > 0)
		it->it.f[0].pos = 0;
	last = it->it.last;
	it->it.last = NULL;
	it->it.valid = true;
	mtx_unlock(&it->it.mtx);
	iok_rele(last);
	return (kIOReturnSuccess);
}

kern_return_t
is_io_iterator_is_valid(io_object_t iterator, boolean_t *is_valid)
{

	if (iterator == NULL || iterator->type != IOK_ITERATOR)
		return (kIOReturnBadArgument);
	*is_valid = iterator->it.valid;
	return (kIOReturnSuccess);
}

static kern_return_t
iok_get_matching(mach_port_t main_port, const void *buf, size_t len,
    bool first, io_object_t *out)
{
	struct iokit_value *m;
	struct iokit_object **list;
	u_int n;

	CHECK_MAIN(main_port);
	if ((m = iokit_value_unserialize(buf, len)) == NULL)
		return (kIOReturnBadArgument);
	iok_matching(m, &list, &n, first);
	iokit_value_rele(m);
	if (first) {
		*out = n > 0 ? list[0] : NULL;
		free(list, M_IOKIT);
		return (n > 0 ? kIOReturnSuccess : kIOReturnNotFound);
	}
	*out = iok_iterator(list, n);
	return (kIOReturnSuccess);
}

/* A request's inband bytes, 4-byte aligned for the unserializer. */
static void *
iok_aligned(const void *p, size_t len, void **freep)
{

	*freep = NULL;
	if (((uintptr_t)p & 3) == 0)
		return ((void *)(uintptr_t)p);
	*freep = malloc(MAX(len, 1), M_IOKIT, M_WAITOK);
	memcpy(*freep, p, len);
	return (*freep);
}

kern_return_t
is_io_service_get_matching_services_bin(mach_port_t main_port,
    io_struct_inband_t matching, mach_msg_type_number_t matchingCnt,
    io_object_t *existing)
{
	void *f, *p = iok_aligned(matching, matchingCnt, &f);
	kern_return_t kr;

	kr = iok_get_matching(main_port, p, matchingCnt, false, existing);
	free(f, M_IOKIT);
	return (kr);
}

kern_return_t
is_io_service_get_matching_service_bin(mach_port_t main_port,
    io_struct_inband_t matching, mach_msg_type_number_t matchingCnt,
    io_object_t *service)
{
	void *f, *p = iok_aligned(matching, matchingCnt, &f);
	kern_return_t kr;

	kr = iok_get_matching(main_port, p, matchingCnt, true, service);
	free(f, M_IOKIT);
	return (kr);
}

kern_return_t
is_io_service_get_matching_services_ool(mach_port_t main_port,
    io_buf_ptr_t matching, mach_msg_type_number_t matchingCnt,
    kern_return_t *result, io_object_t *existing)
{
	size_t len;
	void *p;

	if ((p = iok_ool_in(matching, matchingCnt, &len)) == NULL) {
		iok_ool_done(matching);
		return (kIOReturnBadArgument);
	}
	*result = iok_get_matching(main_port, p, len, false, existing);
	iok_ool_done(matching);
	return (kIOReturnSuccess);
}

kern_return_t
is_io_service_get_matching_service_ool(mach_port_t main_port,
    io_buf_ptr_t matching, mach_msg_type_number_t matchingCnt,
    kern_return_t *result, io_object_t *service)
{
	size_t len;
	void *p;

	if ((p = iok_ool_in(matching, matchingCnt, &len)) == NULL) {
		iok_ool_done(matching);
		return (kIOReturnBadArgument);
	}
	*result = iok_get_matching(main_port, p, len, true, service);
	iok_ool_done(matching);
	return (kIOReturnSuccess);
}

/* The XML forms (IOKit.framework's before 20140421): not here. */
kern_return_t
is_io_service_get_matching_services(mach_port_t main_port,
    io_string_t matching, io_object_t *existing)
{

	return (kIOReturnUnsupported);
}

kern_return_t
is_io_service_get_matching_service(mach_port_t main_port,
    io_string_t matching, io_object_t *service)
{

	return (kIOReturnUnsupported);
}

static kern_return_t
iok_match_table(io_object_t service, const void *buf, size_t len,
    boolean_t *matches)
{
	struct iokit_value *m;

	CHECK_ENTRY(service);
	if ((m = iokit_value_unserialize(buf, len)) == NULL)
		return (kIOReturnBadArgument);
	sx_slock(&iokit_sx);
	*matches = iok_is_service(service) && iok_match(service, m);
	sx_sunlock(&iokit_sx);
	iokit_value_rele(m);
	return (kIOReturnSuccess);
}

kern_return_t
is_io_service_match_property_table_bin(io_object_t service,
    io_struct_inband_t matching, mach_msg_type_number_t matchingCnt,
    boolean_t *matches)
{
	void *f, *p = iok_aligned(matching, matchingCnt, &f);
	kern_return_t kr;

	kr = iok_match_table(service, p, matchingCnt, matches);
	free(f, M_IOKIT);
	return (kr);
}

kern_return_t
is_io_service_match_property_table_ool(io_object_t service,
    io_buf_ptr_t matching, mach_msg_type_number_t matchingCnt,
    kern_return_t *result, boolean_t *matches)
{
	size_t len;
	void *p;

	if ((p = iok_ool_in(matching, matchingCnt, &len)) == NULL) {
		iok_ool_done(matching);
		return (kIOReturnBadArgument);
	}
	*result = iok_match_table(service, p, len, matches);
	iok_ool_done(matching);
	return (kIOReturnSuccess);
}

kern_return_t
is_io_service_match_property_table(io_object_t service, io_string_t matching,
    boolean_t *matches)
{

	return (kIOReturnUnsupported);
}

/* registry iterators */

kern_return_t
is_io_registry_create_iterator(mach_port_t main_port, io_name_t plane,
    uint32_t options, io_object_t *iterator)
{
	int p;

	CHECK_MAIN(main_port);
	if ((p = iok_plane(plane)) < 0)
		return (kIOReturnBadArgument);
	*iterator = iok_registry_iterator(iokit_root, p, options);
	return (kIOReturnSuccess);
}

kern_return_t
is_io_registry_entry_create_iterator(io_object_t registry_entry,
    io_name_t plane, uint32_t options, io_object_t *iterator)
{
	int p;

	CHECK_ENTRY(registry_entry);
	if ((p = iok_plane(plane)) < 0)
		return (kIOReturnBadArgument);
	*iterator = iok_registry_iterator(registry_entry, p, options);
	return (kIOReturnSuccess);
}

kern_return_t
is_io_registry_iterator_enter_entry(io_object_t iterator)
{
	struct iokit_object *it = iterator, *last;
	struct iok_frame nf;

	if (it == NULL || it->type != IOK_ITERATOR || it->it.plane < 0)
		return (kIOReturnBadArgument);
	mtx_lock(&it->it.mtx);
	last = iok_hold(it->it.last);
	mtx_unlock(&it->it.mtx);
	if (last == NULL)
		return (kIOReturnNoDevice);
	memset(&nf, 0, sizeof(nf));
	sx_slock(&iokit_sx);
	iok_frame_fill(&nf, last, it->it.plane,
	    (it->it.options & kIORegistryIterateParents) != 0);
	sx_sunlock(&iokit_sx);
	iok_rele(last);
	mtx_lock(&it->it.mtx);
	if (it->it.depth >= IOK_MAXFRAMES) {
		mtx_unlock(&it->it.mtx);
		while (nf.n > 0)
			iok_rele(nf.list[--nf.n]);
		free(nf.list, M_IOKIT);
		iok_rele(nf.parent);
		return (kIOReturnNoMemory);
	}
	it->it.f[it->it.depth++] = nf;
	/* a recursive iterator must not enter it a second time (iok_next) */
	last = NULL;
	if ((it->it.options & kIORegistryIterateRecursively) != 0) {
		last = it->it.last;
		it->it.last = NULL;
	}
	mtx_unlock(&it->it.mtx);
	iok_rele(last);
	return (kIOReturnSuccess);
}

/*
 * xnu's recursive iterator enters each entry as it returns it, and
 * exitEntry leaves the newest level: the one of the entry just returned,
 * whose relatives are then skipped.  Here the entering waits for the next
 * call (iok_next descends into it->it.last), so that level is not there
 * yet: exiting it is not entering it.  DiskArbitration walks an IOMedia's
 * parents that way and exits at the IOBlockStorageDevice; popping the
 * level above and making its entry current again had iok_next enter that
 * one again and return the device again, for ever (diskarbitrationd spun
 * and the Apple root stalled behind it).
 */
kern_return_t
is_io_registry_iterator_exit_entry(io_object_t iterator)
{
	struct iokit_object *it = iterator, *last;
	struct iok_frame f;
	bool recursive;

	if (it == NULL || it->type != IOK_ITERATOR || it->it.plane < 0)
		return (kIOReturnBadArgument);
	recursive = (it->it.options & kIORegistryIterateRecursively) != 0;
	mtx_lock(&it->it.mtx);
	if (recursive && it->it.last != NULL) {
		/* the level not entered yet: skip it */
		last = it->it.last;
		it->it.last = NULL;
		mtx_unlock(&it->it.mtx);
		iok_rele(last);
		return (kIOReturnSuccess);
	}
	if (it->it.depth <= 1) {
		mtx_unlock(&it->it.mtx);
		return (kIOReturnNoDevice);
	}
	f = it->it.f[--it->it.depth];
	memset(&it->it.f[it->it.depth], 0, sizeof(f));
	/*
	 * Without recursion the entry entered is current again (to enter it
	 * again); with it, the walk goes on after it, not into it.
	 */
	last = it->it.last;
	it->it.last = recursive ? NULL : iok_hold(f.parent);
	mtx_unlock(&it->it.mtx);
	iok_rele(last);
	while (f.n > 0)
		iok_rele(f.list[--f.n]);
	free(f.list, M_IOKIT);
	iok_rele(f.parent);
	return (kIOReturnSuccess);
}

static kern_return_t
iok_relatives(io_object_t e, io_name_t plane, bool parents,
    io_object_t *iterator)
{
	int p;

	CHECK_ENTRY(e);
	if ((p = iok_plane(plane)) < 0)
		return (kIOReturnBadArgument);
	*iterator = iok_registry_iterator(e, p, parents ?
	    kIORegistryIterateParents : 0);
	return (kIOReturnSuccess);
}

kern_return_t
is_io_registry_entry_get_child_iterator(io_object_t registry_entry,
    io_name_t plane, io_object_t *iterator)
{

	return (iok_relatives(registry_entry, plane, false, iterator));
}

kern_return_t
is_io_registry_entry_get_parent_iterator(io_object_t registry_entry,
    io_name_t plane, io_object_t *iterator)
{

	return (iok_relatives(registry_entry, plane, true, iterator));
}

/* entries */

kern_return_t
is_io_registry_get_root_entry(mach_port_t main_port, io_object_t *root)
{

	CHECK_MAIN(main_port);
	*root = iok_hold(iokit_root);
	return (kIOReturnSuccess);
}

kern_return_t
is_io_registry_entry_from_path(mach_port_t main_port, io_string_t path,
    io_object_t *registry_entry)
{

	CHECK_MAIN(main_port);
	*registry_entry = iok_from_path(path);
	return (*registry_entry != NULL ? kIOReturnSuccess : kIOReturnNotFound);
}

kern_return_t
is_io_registry_entry_from_path_ool(mach_port_t main_port,
    io_string_inband_t path, io_buf_ptr_t path_ool,
    mach_msg_type_number_t path_oolCnt, kern_return_t *result,
    io_object_t *registry_entry)
{
	char *p = NULL;
	size_t len;
	void *b;

	*registry_entry = NULL;
	if (!iok_is_main(main_port)) {
		iok_ool_done(path_ool);
		return (kIOReturnNotPrivileged);
	}
	if (path_ool != NULL) {
		if ((b = iok_ool_in(path_ool, path_oolCnt, &len)) == NULL ||
		    len == 0) {
			iok_ool_done(path_ool);
			return (kIOReturnBadArgument);
		}
		p = malloc(len + 1, M_IOKIT, M_WAITOK);
		memcpy(p, b, len);
		p[len] = '\0';
		iok_ool_done(path_ool);
	}
	*registry_entry = iok_from_path(p != NULL ? p : path);
	free(p, M_IOKIT);
	*result = *registry_entry != NULL ? kIOReturnSuccess :
	    kIOReturnNotFound;
	return (kIOReturnSuccess);
}

kern_return_t
is_io_registry_entry_in_plane(io_object_t registry_entry, io_name_t plane,
    boolean_t *inPlane)
{
	int p;

	CHECK_ENTRY(registry_entry);
	sx_slock(&iokit_sx);
	*inPlane = (p = iok_plane(plane)) >= 0 &&
	    iok_in_plane(registry_entry, p);
	sx_sunlock(&iokit_sx);
	return (kIOReturnSuccess);
}

kern_return_t
is_io_registry_entry_get_name(io_object_t registry_entry, io_name_t name)
{

	CHECK_ENTRY(registry_entry);
	strlcpy(name, registry_entry->e.name, sizeof(io_name_t));
	return (kIOReturnSuccess);
}

kern_return_t
is_io_registry_entry_get_name_in_plane(io_object_t registry_entry,
    io_name_t plane, io_name_t name)
{
	int p = -1;

	CHECK_ENTRY(registry_entry);
	if (plane[0] != '\0' && (p = iok_plane(plane)) < 0)
		return (kIOReturnBadArgument);
	sx_slock(&iokit_sx);
	strlcpy(name, iok_name(registry_entry, p), sizeof(io_name_t));
	sx_sunlock(&iokit_sx);
	return (kIOReturnSuccess);
}

kern_return_t
is_io_registry_entry_get_location_in_plane(io_object_t registry_entry,
    io_name_t plane, io_name_t location)
{

	CHECK_ENTRY(registry_entry);
	if (registry_entry->e.location[0] == '\0')
		return (kIOReturnNotFound);
	strlcpy(location, registry_entry->e.location, sizeof(io_name_t));
	return (kIOReturnSuccess);
}

kern_return_t
is_io_registry_entry_get_path(io_object_t registry_entry, io_name_t plane,
    io_string_t path)
{
	int p, error;

	CHECK_ENTRY(registry_entry);
	if ((p = iok_plane(plane)) < 0)
		return (kIOReturnBadArgument);
	sx_slock(&iokit_sx);
	error = iok_path(registry_entry, p, path, sizeof(io_string_t));
	sx_sunlock(&iokit_sx);
	return (error == 0 ? kIOReturnSuccess : kIOReturnBadArgument);
}

kern_return_t
is_io_registry_entry_get_path_ool(io_object_t registry_entry,
    io_name_t plane, io_string_inband_t path, io_buf_ptr_t *path_ool,
    mach_msg_type_number_t *path_oolCnt)
{
	int p, error;

	CHECK_ENTRY(registry_entry);
	*path_ool = NULL;
	*path_oolCnt = 0;
	if ((p = iok_plane(plane)) < 0)
		return (kIOReturnBadArgument);
	sx_slock(&iokit_sx);
	error = iok_path(registry_entry, p, path, sizeof(io_string_inband_t));
	sx_sunlock(&iokit_sx);
	return (error == 0 ? kIOReturnSuccess : kIOReturnBadArgument);
}

kern_return_t
is_io_registry_entry_get_registry_entry_id(io_object_t registry_entry,
    uint64_t *entry_id)
{

	CHECK_ENTRY(registry_entry);
	*entry_id = registry_entry->e.id;
	return (kIOReturnSuccess);
}

kern_return_t
is_io_device_tree_entry_exists_with_name(mach_port_t main_port,
    io_name_t name, boolean_t *exists)
{
	struct iokit_object *e;

	CHECK_MAIN(main_port);
	*exists = FALSE;
	sx_slock(&iokit_sx);
	TAILQ_FOREACH(e, &iokit_entries, e.all)
		if (e->e.parent[IOKIT_PLANE_DEVICETREE] != NULL &&
		    strcmp(iok_name(e, IOKIT_PLANE_DEVICETREE), name) == 0) {
			*exists = TRUE;
			break;
		}
	sx_sunlock(&iokit_sx);
	return (kIOReturnSuccess);
}

/* properties */

static kern_return_t
iok_value_out(const struct iokit_value *v, mach_vm_address_t buf,
    mach_vm_size_t *bufsize, io_buf_ptr_t *properties,
    mach_msg_type_number_t *propertiesCnt)
{
	char *s;
	size_t len;

	iokit_value_serialize(v, &s, &len);
	*properties = NULL;
	*propertiesCnt = 0;
	if (buf != 0 && bufsize != NULL && len <= *bufsize) {
		*bufsize = len;
		len = copyout(s, (void *)buf, len) != 0;
		free(s, M_MACH_VM);
		return (len ? kIOReturnVMError : kIOReturnSuccess);
	}
	if (bufsize != NULL)
		*bufsize = 0;
	return (iok_ool_out(s, len, properties, propertiesCnt));
}

kern_return_t
is_io_registry_entry_get_properties_bin_buf(io_object_t registry_entry,
    mach_vm_address_t buf, mach_vm_size_t *bufsize, io_buf_ptr_t *properties,
    mach_msg_type_number_t *propertiesCnt)
{
	struct iokit_value *all, *props;
	kern_return_t kr;
	uint32_t i;

	CHECK_ENTRY(registry_entry);
	sx_slock(&iokit_sx);
	all = registry_entry->e.props;
	if (iok_hides(registry_entry)) {
		props = iokit_value_dict();
		for (i = 0; i < all->count; i++)
			if (strcmp(all->items[2 * i]->str,
			    registry_entry->e.hidekey) != 0)
				iokit_value_dict_set(props,
				    all->items[2 * i]->str,
				    iokit_value_hold(all->items[2 * i + 1]));
	} else
		props = iokit_value_hold(all);
	sx_sunlock(&iokit_sx);
	kr = iok_value_out(props, buf, bufsize, properties, propertiesCnt);
	iokit_value_rele(props);
	return (kr);
}

kern_return_t
is_io_registry_entry_get_properties_bin(io_object_t registry_entry,
    io_buf_ptr_t *properties, mach_msg_type_number_t *propertiesCnt)
{

	return (is_io_registry_entry_get_properties_bin_buf(registry_entry, 0,
	    NULL, properties, propertiesCnt));
}

/* A property of e, or with recursion of its parents (or children) in a
 * plane, held. */
static struct iokit_value *
iok_find_property(struct iokit_object *e, int plane, const char *key,
    uint32_t options)
{
	struct iokit_value *v;
	struct iokit_object *c;

	sx_assert(&iokit_sx, SA_LOCKED);
	if ((v = iok_property(e, key)) != NULL)
		return (iokit_value_hold(v));
	if ((options & kIORegistryIterateRecursively) == 0 || plane < 0)
		return (NULL);
	if (options & kIORegistryIterateParents) {
		for (c = e->e.parent[plane]; c != NULL;
		    c = c->e.parent[plane])
			if ((v = iok_property(c, key)) != NULL)
				return (iokit_value_hold(v));
		return (NULL);
	}
	TAILQ_FOREACH(c, &e->e.children[plane], e.sibling[plane])
		if ((v = iok_find_property(c, plane, key, options)) != NULL)
			return (v);
	return (NULL);
}

kern_return_t
is_io_registry_entry_get_property_bin_buf(io_object_t registry_entry,
    io_name_t plane, io_name_t property_name, uint32_t options,
    mach_vm_address_t buf, mach_vm_size_t *bufsize, io_buf_ptr_t *properties,
    mach_msg_type_number_t *propertiesCnt)
{
	struct iokit_value *v;
	kern_return_t kr;

	CHECK_ENTRY(registry_entry);
	sx_slock(&iokit_sx);
	v = iok_find_property(registry_entry, plane[0] != '\0' ?
	    iok_plane(plane) : -1, property_name, options);
	sx_sunlock(&iokit_sx);
	if (v == NULL)
		return (kIOReturnNotFound);
	kr = iok_value_out(v, buf, bufsize, properties, propertiesCnt);
	iokit_value_rele(v);
	return (kr);
}

kern_return_t
is_io_registry_entry_get_property_bin(io_object_t registry_entry,
    io_name_t plane, io_name_t property_name, uint32_t options,
    io_buf_ptr_t *properties, mach_msg_type_number_t *propertiesCnt)
{

	return (is_io_registry_entry_get_property_bin_buf(registry_entry,
	    plane, property_name, options, 0, NULL, properties,
	    propertiesCnt));
}

/* A property's raw bytes: data, a string's text, a number's low bytes. */
kern_return_t
is_io_registry_entry_get_property_bytes(io_object_t registry_entry,
    io_name_t property_name, io_struct_inband_t data,
    mach_msg_type_number_t *dataCnt)
{
	struct iokit_value *v;
	const void *p = NULL;
	size_t len = 0;
	uint64_t n;
	kern_return_t kr = kIOReturnSuccess;

	CHECK_ENTRY(registry_entry);
	sx_slock(&iokit_sx);
	v = iok_property(registry_entry, property_name);
	if (v == NULL)
		kr = kIOReturnNoResources;
	else switch (v->type) {
	case IOV_DATA:
		p = v->data;
		len = v->count;
		break;
	case IOV_STRING:
	case IOV_SYMBOL:
		p = v->str;
		len = v->count + 1;
		break;
	case IOV_NUMBER:
		n = v->num;
		p = &n;
		len = v->bits / 8;
		break;
	case IOV_BOOL:
		p = v->b ? "Yes" : "No";
		len = strlen(p);
		break;
	default:
		kr = kIOReturnBadArgument;
		break;
	}
	if (kr == kIOReturnSuccess) {
		if (len > *dataCnt)
			kr = kIOReturnIPCError;
		else {
			memcpy(data, p, len);
			*dataCnt = len;
		}
	}
	sx_sunlock(&iokit_sx);
	return (kr);
}

/* The XML forms: not here (IOKit.framework uses the _bin ones). */
kern_return_t
is_io_registry_entry_get_properties(io_object_t registry_entry,
    io_buf_ptr_t *properties, mach_msg_type_number_t *propertiesCnt)
{

	return (kIOReturnUnsupported);
}

kern_return_t
is_io_registry_entry_get_property(io_object_t registry_entry,
    io_name_t property_name, io_buf_ptr_t *properties,
    mach_msg_type_number_t *propertiesCnt)
{

	return (kIOReturnUnsupported);
}

kern_return_t
is_io_registry_entry_get_property_recursively(io_object_t registry_entry,
    io_name_t plane, io_name_t property_name, uint32_t options,
    io_buf_ptr_t *properties, mach_msg_type_number_t *propertiesCnt)
{

	return (kIOReturnUnsupported);
}

kern_return_t
is_io_registry_entry_set_properties(io_object_t registry_entry,
    io_buf_ptr_t properties, mach_msg_type_number_t propertiesCnt,
    kern_return_t *result)
{
	struct iokit_object *e = registry_entry;
	struct iokit_value *d, *k, *v;
	const void *buf;
	size_t len;
	uint32_t i;

	/*
	 * Only a writable entry (iokit_entry_set_writable: the NVRAM's
	 * options) takes properties, each key of the dictionary, from root
	 * (IODTNVRAM's setProperties wants the NVRAM write privilege).
	 */
	if (e == NULL || e->type != IOK_ENTRY || !e->e.writable) {
		iok_ool_done(properties);
		*result = kIOReturnUnsupported;
		return (kIOReturnSuccess);
	}
	if (curthread->td_ucred->cr_uid != 0) {
		iok_ool_done(properties);
		*result = kIOReturnNotPrivileged;
		return (kIOReturnSuccess);
	}
	if ((buf = iok_ool_in(properties, propertiesCnt, &len)) == NULL ||
	    (d = iokit_value_unserialize(buf, len)) == NULL) {
		iok_ool_done(properties);
		*result = kIOReturnBadArgument;
		return (kIOReturnSuccess);
	}
	iok_ool_done(properties);
	if (d->type != IOV_DICT) {
		iokit_value_rele(d);
		*result = kIOReturnBadArgument;
		return (kIOReturnSuccess);
	}
	sx_xlock(&iokit_sx);
	for (i = 0; i < d->count; i++) {
		k = d->items[2 * i];
		v = d->items[2 * i + 1];
		if (strcmp(k->str, "IONVRAM-DELETE-PROPERTY") == 0) {
			if (iokit_value_cstr(v) != NULL)
				(void)iokit_value_dict_remove(e->e.props,
				    iokit_value_cstr(v));
			continue;
		}
		iokit_value_dict_set(e->e.props, k->str, iokit_value_hold(v));
	}
	sx_xunlock(&iokit_sx);
	iokit_value_rele(d);
	*result = kIOReturnSuccess;
	return (kIOReturnSuccess);
}

/* services */

kern_return_t
is_io_service_get_busy_state(io_object_t service, uint32_t *busyState)
{

	CHECK_ENTRY(service);
	*busyState = 0;
	return (kIOReturnSuccess);
}

kern_return_t
is_io_service_get_state(io_object_t service, uint64_t *state,
    uint32_t *busy_state, uint64_t *accumulated_busy_time)
{

	CHECK_ENTRY(service);
	*state = kIOServiceRegisteredState | kIOServiceMatchedState |
	    kIOServiceFirstPublishState | kIOServiceFirstMatchState;
	*busy_state = 0;
	*accumulated_busy_time = 0;
	return (kIOReturnSuccess);
}

kern_return_t
is_io_service_wait_quiet(io_object_t service, mach_timespec_t wait_time)
{

	CHECK_ENTRY(service);
	return (kIOReturnSuccess);
}

kern_return_t
is_io_service_wait_quiet_with_options(io_object_t service,
    mach_timespec_t wait_time, uint32_t options)
{

	CHECK_ENTRY(service);
	return (kIOReturnSuccess);
}

kern_return_t
is_io_service_request_probe(io_object_t service, uint32_t options)
{

	CHECK_ENTRY(service);
	return (kIOReturnSuccess);
}

kern_return_t
is_io_service_get_authorization_id(io_object_t service,
    uint64_t *authorization_id)
{

	CHECK_ENTRY(service);
	*authorization_id = 0;
	return (kIOReturnSuccess);
}

kern_return_t
is_io_service_set_authorization_id(io_object_t service,
    uint64_t authorization_id)
{

	CHECK_ENTRY(service);
	return (kIOReturnUnsupported);
}

kern_return_t
is_io_server_version(mach_port_t main_port, uint64_t *version)
{

	*version = IOKIT_SERVER_VERSION;
	return (kIOReturnSuccess);
}

/* notifications */

#define	IOK_NOTIFICATION_MSG_ID		53	/* kOSNotificationMessageID */
#define	IOK_PUBLISH_TYPE		100	/* kIOServicePublishNotificationType */
#define	IOK_MATCHED_TYPE		101	/* kIOServiceMatchedNotificationType */
#define	IOK_ASYNC_REF64_COUNT		8	/* kOSAsyncRef64Count */

/*
 * IOServiceUserNotification's ping: a header and an OSNotificationHeader64
 * {size 0, the type, the reference}, with a send right to the notification
 * (the iterator) as the message's reply port: IOKitLib's
 * IODispatchCalloutFromCFMessage calls the client's callback with that
 * name, if the client still has a right to it besides the message's.
 * The caller holds it.  Not sent when the port's queue is full.
 */
static void
iok_note_ping(struct iokit_object *it)
{
	mach_msg_header_t *h;
	ipc_kmsg_t kmsg;
	mach_port_t self;
	uint8_t *b;
	uint32_t size;

	if (!IP_VALID(it->it.wake))
		return;
	size = sizeof(*h) + 8 + 8 * IOK_ASYNC_REF64_COUNT;
	kmsg = ipc_kmsg_alloc(size + MAX_TRAILER_SIZE);
	if (kmsg == IKM_NULL)
		return;
	self = iok_make_port(iok_hold(it));
	h = kmsg->ikm_header;
	h->msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_PORT_SEND,
	    IP_VALID((ipc_port_t)self) ? MACH_MSG_TYPE_PORT_SEND : 0);
	h->msgh_size = size;
	h->msgh_remote_port = (mach_port_t)ipc_port_copy_send(it->it.wake);
	h->msgh_local_port = self;
	h->msgh_voucher_port = 0;
	h->msgh_id = IOK_NOTIFICATION_MSG_ID;
	if (!IP_VALID((ipc_port_t)h->msgh_remote_port)) {
		if (IP_VALID((ipc_port_t)self))
			ipc_port_release_send((ipc_port_t)self);
		ipc_kmsg_free(kmsg);
		return;
	}
	b = (uint8_t *)(h + 1);
	*(uint32_t *)b = 0;
	*(uint32_t *)(b + 4) = it->it.ntype;
	memcpy(b + 8, it->it.nref, 8 * IOK_ASYNC_REF64_COUNT);
	ipc_kmsg_init_kernel_trailer(kmsg);
	if (ipc_mqueue_send(kmsg, MACH_SEND_TIMEOUT, 0) != MACH_MSG_SUCCESS)
		ipc_kmsg_destroy(kmsg);
}

/*
 * e, attached and with its properties set, is published
 * (IOService::registerService): each matching notification that waits
 * for one like it has it added, and its port a message if the client has
 * read all that came before.  darwin.ko calls this for what it adds after
 * the registry was built; what is there when a notification is made is
 * in it from the start.
 */
void
iokit_entry_publish(struct iokit_object *e)
{
	struct iokit_object *it, **nl, **ol, **pings;
	struct iok_frame *f;
	u_int i, npings = 0;
	bool match, ping;

	sx_xlock(&iokit_note_sx);
	i = 0;
	TAILQ_FOREACH(it, &iokit_notes, it.nlink)
		i++;
	pings = malloc((i + 1) * sizeof(*pings), M_IOKIT, M_WAITOK);
	TAILQ_FOREACH(it, &iokit_notes, it.nlink) {
		sx_slock(&iokit_sx);
		match = e->e.live && iok_is_service(e) &&
		    iok_match(e, it->it.match);
		sx_sunlock(&iokit_sx);
		/* one on its way out (iokit_obj_free waits for the lock) */
		if (!match || !refcount_acquire_if_not_zero(&it->refs))
			continue;
		pings[npings++] = it;
		/* only publishers change the list, and they are one here */
		f = &it->it.f[0];
		nl = malloc((f->n + 1) * sizeof(*nl), M_IOKIT, M_WAITOK);
		mtx_lock(&it->it.mtx);
		ol = f->list;
		if (f->n != 0)
			memcpy(nl, ol, f->n * sizeof(*nl));
		nl[f->n] = iok_hold(e);
		f->list = nl;
		f->n++;
		ping = it->it.narmed;
		it->it.narmed = false;
		mtx_unlock(&it->it.mtx);
		free(ol, M_IOKIT);
		if (!ping)
			pings[npings - 1] = (void *)((uintptr_t)it | 1);
	}
	sx_xunlock(&iokit_note_sx);
	/* without the lock, which freeing the last reference takes */
	for (i = 0; i < npings; i++) {
		it = (void *)((uintptr_t)pings[i] & ~(uintptr_t)1);
		if (((uintptr_t)pings[i] & 1) == 0)
			iok_note_ping(it);
		iok_rele(it);
	}
	free(pings, M_IOKIT);
}

static kern_return_t
iok_add_notification(mach_port_t main_port, const char *type,
    const void *buf, size_t len, mach_port_t wake_port,
    const uint64_t *ref, u_int nref, io_object_t *notification)
{
	struct iokit_value *m;
	struct iokit_object **list = NULL, *it;
	u_int n = 0;
	uint32_t ntype = 0;

	*notification = NULL;
	if (!iok_is_main(main_port)) {
		if (IP_VALID((ipc_port_t)wake_port))
			ipc_port_release_send((ipc_port_t)wake_port);
		return (kIOReturnNotPrivileged);
	}
	if ((m = iokit_value_unserialize(buf, len)) == NULL) {
		if (IP_VALID((ipc_port_t)wake_port))
			ipc_port_release_send((ipc_port_t)wake_port);
		return (kIOReturnBadArgument);
	}
	/*
	 * What is published already, and then what iokit_entry_publish
	 * says; nothing is told of a termination yet.  On the list before
	 * the look, under the publishers' lock, so that none is missed.
	 */
	if (strcmp(type, "IOServicePublish") == 0 ||
	    strcmp(type, "IOServiceFirstPublish") == 0)
		ntype = IOK_PUBLISH_TYPE;
	else if (strcmp(type, "IOServiceMatched") == 0 ||
	    strcmp(type, "IOServiceFirstMatch") == 0)
		ntype = IOK_MATCHED_TYPE;
	if (ntype == 0) {
		iokit_value_rele(m);
		it = iok_iterator(NULL, 0);
		it->it.wake = (ipc_port_t)wake_port;
		*notification = it;
		return (kIOReturnSuccess);
	}
	sx_xlock(&iokit_note_sx);
	iok_matching(m, &list, &n, false);
	it = iok_iterator(list, n);
	it->it.wake = (ipc_port_t)wake_port;
	it->it.match = m;
	it->it.ntype = ntype;
	if (ref != NULL)
		memcpy(it->it.nref, ref, MIN(nref, IOK_ASYNC_REF64_COUNT) *
		    sizeof(uint64_t));
	TAILQ_INSERT_TAIL(&iokit_notes, it, it.nlink);
	sx_xunlock(&iokit_note_sx);
	*notification = it;
	return (kIOReturnSuccess);
}

kern_return_t
is_io_service_add_notification_bin_64(mach_port_t main_port,
    io_name_t notification_type, io_struct_inband_t matching,
    mach_msg_type_number_t matchingCnt, mach_port_t wake_port,
    io_async_ref64_t reference, mach_msg_type_number_t referenceCnt,
    io_object_t *notification)
{
	void *f, *p = iok_aligned(matching, matchingCnt, &f);
	kern_return_t kr;

	kr = iok_add_notification(main_port, notification_type, p,
	    matchingCnt, wake_port, reference, referenceCnt, notification);
	free(f, M_IOKIT);
	return (kr);
}

kern_return_t
is_io_service_add_notification_bin(mach_port_t main_port,
    io_name_t notification_type, io_struct_inband_t matching,
    mach_msg_type_number_t matchingCnt, mach_port_t wake_port,
    io_async_ref_t reference, mach_msg_type_number_t referenceCnt,
    io_object_t *notification)
{
	void *f, *p = iok_aligned(matching, matchingCnt, &f);
	kern_return_t kr;

	kr = iok_add_notification(main_port, notification_type, p,
	    matchingCnt, wake_port, NULL, 0, notification);
	free(f, M_IOKIT);
	return (kr);
}

static kern_return_t
iok_add_notification_ool(mach_port_t main_port, const char *type,
    io_buf_ptr_t matching, mach_msg_type_number_t matchingCnt,
    mach_port_t wake_port, const uint64_t *ref, u_int nref,
    kern_return_t *result, io_object_t *notification)
{
	size_t len;
	void *p;

	if ((p = iok_ool_in(matching, matchingCnt, &len)) == NULL) {
		iok_ool_done(matching);
		if (IP_VALID((ipc_port_t)wake_port))
			ipc_port_release_send((ipc_port_t)wake_port);
		return (kIOReturnBadArgument);
	}
	*result = iok_add_notification(main_port, type, p, len, wake_port,
	    ref, nref, notification);
	iok_ool_done(matching);
	return (kIOReturnSuccess);
}

kern_return_t
is_io_service_add_notification_ool_64(mach_port_t main_port,
    io_name_t notification_type, io_buf_ptr_t matching,
    mach_msg_type_number_t matchingCnt, mach_port_t wake_port,
    io_async_ref64_t reference, mach_msg_type_number_t referenceCnt,
    kern_return_t *result, io_object_t *notification)
{

	return (iok_add_notification_ool(main_port, notification_type,
	    matching, matchingCnt, wake_port, reference, referenceCnt,
	    result, notification));
}

kern_return_t
is_io_service_add_notification_ool(mach_port_t main_port,
    io_name_t notification_type, io_buf_ptr_t matching,
    mach_msg_type_number_t matchingCnt, mach_port_t wake_port,
    io_async_ref_t reference, mach_msg_type_number_t referenceCnt,
    kern_return_t *result, io_object_t *notification)
{

	return (iok_add_notification_ool(main_port, notification_type,
	    matching, matchingCnt, wake_port, NULL, 0, result,
	    notification));
}

/* The XML forms. */
kern_return_t
is_io_service_add_notification(mach_port_t main_port,
    io_name_t notification_type, io_string_t matching, mach_port_t wake_port,
    io_async_ref_t reference, mach_msg_type_number_t referenceCnt,
    io_object_t *notification)
{

	if (IP_VALID((ipc_port_t)wake_port))
		ipc_port_release_send((ipc_port_t)wake_port);
	return (kIOReturnUnsupported);
}

kern_return_t
is_io_service_add_notification_64(mach_port_t main_port,
    io_name_t notification_type, io_string_t matching, mach_port_t wake_port,
    io_async_ref64_t reference, mach_msg_type_number_t referenceCnt,
    io_object_t *notification)
{

	if (IP_VALID((ipc_port_t)wake_port))
		ipc_port_release_send((ipc_port_t)wake_port);
	return (kIOReturnUnsupported);
}

static kern_return_t
iok_add_interest(io_object_t service, mach_port_t wake_port,
    io_object_t *notification)
{
	struct iokit_object *n;

	if (service == NULL || service->type != IOK_ENTRY) {
		if (IP_VALID((ipc_port_t)wake_port))
			ipc_port_release_send((ipc_port_t)wake_port);
		return (kIOReturnBadArgument);
	}
	n = iok_alloc(IOK_NOTIFY, NULL);
	n->n.wake = (ipc_port_t)wake_port;
	*notification = n;
	return (kIOReturnSuccess);
}

kern_return_t
is_io_service_add_interest_notification_64(io_object_t service,
    io_name_t type_of_interest, mach_port_t wake_port,
    io_async_ref64_t reference, mach_msg_type_number_t referenceCnt,
    io_object_t *notification)
{

	return (iok_add_interest(service, wake_port, notification));
}

kern_return_t
is_io_service_add_interest_notification(io_object_t service,
    io_name_t type_of_interest, mach_port_t wake_port,
    io_async_ref_t reference, mach_msg_type_number_t referenceCnt,
    io_object_t *notification)
{

	return (iok_add_interest(service, wake_port, notification));
}

kern_return_t
is_io_service_acknowledge_notification(io_object_t service,
    natural_t notify_ref, natural_t response)
{

	CHECK_ENTRY(service);
	return (kIOReturnSuccess);
}

/* user clients */

kern_return_t
is_io_service_open_extended(io_object_t service, task_t owningTask,
    uint32_t connect_type, NDR_record_t ndr, io_buf_ptr_t properties,
    mach_msg_type_number_t propertiesCnt, kern_return_t *result,
    io_connect_t *connection)
{
	struct iokit_object *c;
	const struct iokit_uc_ops *ops;
	const char *cls;
	char *chain;
	void *arg, *priv;
	size_t len;
	int kr;

	iok_ool_done(properties);
	*connection = NULL;
	CHECK_ENTRY(service);
	sx_slock(&iokit_uc_sx);
	sx_slock(&iokit_sx);
	ops = service->e.ucops;
	arg = service->e.ucarg;
	cls = iokit_value_cstr(iokit_value_dict_get(service->e.props,
	    "IOUserClientClass"));
	chain = NULL;
	if (cls != NULL) {
		/* "<class>\0IOUserClient\0IOService\0IORegistryEntry\0\0" */
		len = strlen(cls) + 1;
		chain = malloc(len + sizeof("IOUserClient\0IOService\0"
		    "IORegistryEntry\0"), M_IOKIT, M_WAITOK | M_ZERO);
		memcpy(chain, cls, len);
		memcpy(chain + len, "IOUserClient\0IOService\0"
		    "IORegistryEntry\0", sizeof("IOUserClient\0IOService\0"
		    "IORegistryEntry\0"));
	}
	sx_sunlock(&iokit_sx);
	if (chain == NULL) {
		sx_sunlock(&iokit_uc_sx);
		*result = kIOReturnUnsupported;	/* no newUserClient */
		return (kIOReturnSuccess);
	}
	priv = NULL;
	if (ops != NULL &&
	    (kr = ops->open(arg, connect_type, curproc, &priv)) != 0) {
		sx_sunlock(&iokit_uc_sx);
		free(chain, M_IOKIT);
		*result = kr;
		return (kIOReturnSuccess);
	}
	c = iok_alloc(IOK_CONNECT, chain);
	c->c.service = iok_hold(service);
	c->c.ctype = connect_type;
	if (ops != NULL) {
		c->c.ops = ops;
		c->c.priv = priv;
		c->c.hadops = true;
		mtx_lock(&iokit_uc_mtx);
		LIST_INSERT_HEAD(&iokit_ucs, c, c.uclink);
		mtx_unlock(&iokit_uc_mtx);
	}
	sx_sunlock(&iokit_uc_sx);
	*connection = c;
	*result = kIOReturnSuccess;
	return (kIOReturnSuccess);
}

/*
 * Holds iokit_uc_sx shared for a call to c's user client.  If it has
 * none, no lock is held and the result is kIOReturnUnsupported if it
 * never had one, kIOReturnNotOpen if darwin.ko closed it.
 */
static kern_return_t
iok_uc_enter(io_connect_t c)
{

	if (c == NULL || c->type != IOK_CONNECT)
		return (kIOReturnBadArgument);
	sx_slock(&iokit_uc_sx);
	if (c->c.ops != NULL)
		return (kIOReturnSuccess);
	sx_sunlock(&iokit_uc_sx);
	return (c->c.hadops ? kIOReturnNotOpen : kIOReturnUnsupported);
}

int
iokit_connect_trap(uint32_t connect, uint32_t index, const uint64_t *args)
{
	ipc_object_t object = IO_NULL;
	struct iokit_object *c = NULL;
	ipc_space_t space;
	ipc_port_t port;
	kern_return_t kr;

	if ((space = current_space()) == IS_NULL ||
	    ipc_object_translate(space, connect, MACH_PORT_RIGHT_SEND,
	    &object) != KERN_SUCCESS)
		return (kIOReturnBadArgument);
	/* object is locked */
	port = (ipc_port_t)object;
	if (ip_active(port) && ip_kotype(port) == IKOT_IOKIT_CONNECT &&
	    (c = (struct iokit_object *)port->ip_kobject) != NULL)
		iok_hold(c);
	ip_unlock(port);
	if (c == NULL)
		return (kIOReturnBadArgument);
	if ((kr = iok_uc_enter(c)) == kIOReturnSuccess) {
		kr = c->c.ops->trap != NULL ?
		    c->c.ops->trap(c->c.priv, index, args) :
		    kIOReturnUnsupported;
		sx_sunlock(&iokit_uc_sx);
	}
	iok_rele(c);
	return (kr);
}

kern_return_t
is_io_service_close(io_connect_t connection)
{

	if (connection == NULL || connection->type != IOK_CONNECT)
		return (kIOReturnBadArgument);
	return (kIOReturnSuccess);
}

kern_return_t
is_io_connect_get_service(io_connect_t connection, io_object_t *service)
{

	if (connection == NULL || connection->type != IOK_CONNECT)
		return (kIOReturnBadArgument);
	*service = iok_hold(connection->c.service);
	return (kIOReturnSuccess);
}

/*
 * The connection keeps its last port; a user client with a notify_port
 * op gets a send right of its own too, with the type and reference.
 */
static kern_return_t
iok_set_notification_port(io_connect_t connection, uint32_t type,
    mach_port_t port, uint64_t reference)
{
	ipc_port_t old, copy;

	if (connection == NULL || connection->type != IOK_CONNECT) {
		if (IP_VALID((ipc_port_t)port))
			ipc_port_release_send((ipc_port_t)port);
		return (kIOReturnBadArgument);
	}
	if (iok_uc_enter(connection) == kIOReturnSuccess) {
		if (connection->c.ops->notify_port != NULL) {
			copy = IP_VALID((ipc_port_t)port) ?
			    ipc_port_copy_send((ipc_port_t)port) : IP_NULL;
			connection->c.ops->notify_port(connection->c.priv,
			    type, IP_VALID(copy) ? copy : NULL, reference);
		}
		sx_sunlock(&iokit_uc_sx);
	}
	old = connection->c.notify;
	connection->c.notify = (ipc_port_t)port;
	if (IP_VALID(old))
		ipc_port_release_send(old);
	return (kIOReturnSuccess);
}

kern_return_t
is_io_connect_set_notification_port(io_connect_t connection,
    uint32_t notification_type, mach_port_t port, uint32_t reference)
{

	return (iok_set_notification_port(connection, notification_type,
	    port, reference));
}

kern_return_t
is_io_connect_set_notification_port_64(io_connect_t connection,
    uint32_t notification_type, mach_port_t port,
    io_user_reference_t reference)
{

	return (iok_set_notification_port(connection, notification_type,
	    port, reference));
}

int
iokit_port_notify(void *p, int32_t id)
{
	ipc_port_t port = p;
	mach_msg_header_t *h;
	ipc_kmsg_t kmsg;
	mach_msg_return_t mr;

	if (!IP_VALID(port))
		return (MACH_SEND_INVALID_DEST);
	kmsg = ipc_kmsg_alloc(sizeof(*h) + MAX_TRAILER_SIZE);
	if (kmsg == IKM_NULL)
		return (MACH_SEND_NO_BUFFER);
	h = kmsg->ikm_header;
	h->msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_PORT_SEND, 0);
	h->msgh_size = sizeof(*h);
	h->msgh_remote_port = (mach_port_t)ipc_port_copy_send(port);
	h->msgh_local_port = MACH_PORT_NULL;
	h->msgh_voucher_port = 0;
	h->msgh_id = id;
	if (!IP_VALID((ipc_port_t)h->msgh_remote_port)) {
		ipc_kmsg_free(kmsg);
		return (MACH_SEND_INVALID_DEST);
	}
	ipc_kmsg_init_kernel_trailer(kmsg);
	/* timeout 0: a full queue already has the receiver's wakeup */
	mr = ipc_mqueue_send(kmsg, MACH_SEND_TIMEOUT, 0);
	if (mr != MACH_MSG_SUCCESS)
		ipc_kmsg_destroy(kmsg);
	return (mr);
}

#define	IOK_ASYNC_COMPLETION_TYPE	150	/* kIOAsyncCompletionNotificationType */
#define	IOK_ASYNC_ARGS_MAX		16	/* kMaxAsyncArgs */

int
iokit_port_async_result(void *p, const uint64_t *reference, int32_t result,
    const uint64_t *args, unsigned nargs)
{
	ipc_port_t port = p;
	mach_msg_header_t *h;
	ipc_kmsg_t kmsg;
	mach_msg_return_t mr;
	uint8_t *b;
	uint32_t size;

	if (!IP_VALID(port))
		return (MACH_SEND_INVALID_DEST);
	if (nargs > IOK_ASYNC_ARGS_MAX)
		return (MACH_SEND_MSG_TOO_SMALL);
	/* the header, OSNotificationHeader64 (8 + 64), the result, the args */
	size = sizeof(*h) + 8 + 8 * IOK_ASYNC_REF64_COUNT + 4 + 8 * nargs;
	kmsg = ipc_kmsg_alloc(roundup2(size, 4) + MAX_TRAILER_SIZE);
	if (kmsg == IKM_NULL)
		return (MACH_SEND_NO_BUFFER);
	h = kmsg->ikm_header;
	h->msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_PORT_SEND, 0);
	h->msgh_size = roundup2(size, 4);
	h->msgh_remote_port = (mach_port_t)ipc_port_copy_send(port);
	h->msgh_local_port = MACH_PORT_NULL;
	h->msgh_voucher_port = 0;
	h->msgh_id = IOK_NOTIFICATION_MSG_ID;
	if (!IP_VALID((ipc_port_t)h->msgh_remote_port)) {
		ipc_kmsg_free(kmsg);
		return (MACH_SEND_INVALID_DEST);
	}
	b = (uint8_t *)(h + 1);
	*(uint32_t *)b = 4 + 8 * nargs;		/* the content's size */
	*(uint32_t *)(b + 4) = IOK_ASYNC_COMPLETION_TYPE;
	memcpy(b + 8, reference, 8 * IOK_ASYNC_REF64_COUNT);
	b += 8 + 8 * IOK_ASYNC_REF64_COUNT;
	memcpy(b, &result, 4);			/* IOAsyncCompletionContent */
	if (nargs != 0)
		memcpy(b + 4, args, 8 * nargs);	/* packed, as xnu's msg64 */
	ipc_kmsg_init_kernel_trailer(kmsg);
	mr = ipc_mqueue_send(kmsg, MACH_SEND_TIMEOUT, 0);
	if (mr != MACH_MSG_SUCCESS)
		ipc_kmsg_destroy(kmsg);
	return (mr);
}

void
iokit_port_release(void *port)
{

	if (IP_VALID((ipc_port_t)port))
		ipc_port_release_send((ipc_port_t)port);
}

/*
 * A method of darwin.ko's user client, synchronous (wake IP_NULL) or
 * async; consumes the wake right unless the method keeps it.
 */
static kern_return_t
iok_uc_method(io_connect_t connection, ipc_port_t wake,
    const uint64_t *ref, mach_msg_type_number_t refcnt, uint32_t selector,
    const uint64_t *scalar_input, mach_msg_type_number_t scalar_inputCnt,
    const void *inband_input, mach_msg_type_number_t inband_inputCnt,
    mach_vm_address_t ool_input, mach_vm_size_t ool_input_size,
    void *inband_output, mach_msg_type_number_t *inband_outputCnt,
    uint64_t *scalar_output, mach_msg_type_number_t *scalar_outputCnt,
    mach_vm_address_t ool_output, mach_vm_size_t *ool_output_size,
    struct iokit_value **var_out)
{
	struct iokit_call call;
	kern_return_t kr;

	if (var_out != NULL)
		*var_out = NULL;
	if ((kr = iok_uc_enter(connection)) != kIOReturnSuccess) {
		if (IP_VALID(wake))
			ipc_port_release_send(wake);
		return (kr);
	}
	call.selector = selector;
	call.scalar_in = scalar_input;
	call.scalar_in_cnt = scalar_inputCnt;
	call.struct_in = inband_input;
	call.struct_in_size = inband_inputCnt;
	call.ool_in = ool_input;
	call.ool_in_size = ool_input_size;
	call.scalar_out = scalar_output;
	call.scalar_out_cnt = *scalar_outputCnt;
	call.struct_out = inband_output;
	call.struct_out_size = *inband_outputCnt;
	call.ool_out = ool_output;
	call.ool_out_size = ool_output_size != NULL ? *ool_output_size : 0;
	call.wake = IP_VALID(wake) ? wake : NULL;
	call.ref = ref;
	call.ref_cnt = refcnt;
	call.var_out_ok = var_out != NULL;
	call.var_out = NULL;
	kr = connection->c.ops->method(connection->c.priv, &call);
	sx_sunlock(&iokit_uc_sx);
	if (call.wake != NULL)
		ipc_port_release_send((ipc_port_t)call.wake);
	if (var_out != NULL && kr == kIOReturnSuccess)
		*var_out = call.var_out;
	else if (call.var_out != NULL)
		iokit_value_rele(call.var_out);
	*scalar_outputCnt = MIN(call.scalar_out_cnt, *scalar_outputCnt);
	*inband_outputCnt = MIN(call.struct_out_size, *inband_outputCnt);
	if (ool_output_size != NULL)
		*ool_output_size = MIN(call.ool_out_size, *ool_output_size);
	return (kr);
}

kern_return_t
is_io_connect_method(io_connect_t connection, uint32_t selector,
    io_scalar_inband64_t scalar_input, mach_msg_type_number_t scalar_inputCnt,
    io_struct_inband_t inband_input, mach_msg_type_number_t inband_inputCnt,
    mach_vm_address_t ool_input, mach_vm_size_t ool_input_size,
    io_struct_inband_t inband_output, mach_msg_type_number_t *inband_outputCnt,
    io_scalar_inband64_t scalar_output,
    mach_msg_type_number_t *scalar_outputCnt, mach_vm_address_t ool_output,
    mach_vm_size_t *ool_output_size)
{

	return (iok_uc_method(connection, IP_NULL, NULL, 0, selector,
	    scalar_input, scalar_inputCnt, inband_input, inband_inputCnt,
	    ool_input, ool_input_size, inband_output, inband_outputCnt,
	    scalar_output, scalar_outputCnt, ool_output, ool_output_size,
	    NULL));
}

kern_return_t
is_io_connect_async_method(io_connect_t connection, mach_port_t wake_port,
    io_async_ref64_t reference, mach_msg_type_number_t referenceCnt,
    uint32_t selector, io_scalar_inband64_t scalar_input,
    mach_msg_type_number_t scalar_inputCnt, io_struct_inband_t inband_input,
    mach_msg_type_number_t inband_inputCnt, mach_vm_address_t ool_input,
    mach_vm_size_t ool_input_size, io_struct_inband_t inband_output,
    mach_msg_type_number_t *inband_outputCnt,
    io_scalar_inband64_t scalar_output,
    mach_msg_type_number_t *scalar_outputCnt, mach_vm_address_t ool_output,
    mach_vm_size_t *ool_output_size)
{

	return (iok_uc_method(connection, (ipc_port_t)wake_port, reference,
	    referenceCnt, selector, scalar_input, scalar_inputCnt,
	    inband_input, inband_inputCnt, ool_input, ool_input_size,
	    inband_output, inband_outputCnt, scalar_output, scalar_outputCnt,
	    ool_output, ool_output_size, NULL));
}

kern_return_t
is_io_connect_method_var_output(io_connect_t connection, uint32_t selector,
    io_scalar_inband64_t scalar_input, mach_msg_type_number_t scalar_inputCnt,
    io_struct_inband_t inband_input, mach_msg_type_number_t inband_inputCnt,
    mach_vm_address_t ool_input, mach_vm_size_t ool_input_size,
    io_struct_inband_t inband_output, mach_msg_type_number_t *inband_outputCnt,
    io_scalar_inband64_t scalar_output,
    mach_msg_type_number_t *scalar_outputCnt, io_buf_ptr_t *var_output,
    mach_msg_type_number_t *var_outputCnt)
{
	struct iokit_value *v;
	kern_return_t kr;
	char *s;
	size_t len;

	*var_output = NULL;
	*var_outputCnt = 0;
	kr = iok_uc_method(connection, IP_NULL, NULL, 0, selector,
	    scalar_input, scalar_inputCnt, inband_input, inband_inputCnt,
	    ool_input, ool_input_size, inband_output, inband_outputCnt,
	    scalar_output, scalar_outputCnt, 0, NULL, &v);
	if (kr != kIOReturnSuccess || v == NULL)
		return (kr);
	/* xnu: the object in XML (OSSerialize::withCapacity), out of line */
	iokit_value_serialize_xml(v, &s, &len);
	iokit_value_rele(v);
	return (iok_ool_out(s, len, var_output, var_outputCnt));
}

/* ---- what no service here implements ---- */

kern_return_t
is_io_connect_map_shared_memory(io_connect_t connection,
    uint32_t memory_type, task_t into_task, mach_vm_address_t *address,
    mach_vm_size_t *size, uint32_t flags, io_name_t property_name,
    io_struct_inband_t inband_output, mach_msg_type_number_t *inband_outputCnt)
{

	return (kIOReturnUnsupported);
}

kern_return_t
is_io_connect_map_memory(io_connect_t connection, uint32_t memory_type,
    task_t into_task, uint32_t *address, uint32_t *size, uint32_t flags)
{

	return (kIOReturnUnsupported);
}

/* IOMapTypes.h */
#define	kIOMapAnywhere		0x00000001
#define	kIOMapReadOnly		0x00001000
#define	IOK_MAP_MASK		(16 * 1024 - 1)

/*
 * clientMemoryForType's memory, shared into the caller's map (another
 * task's isn't supported), not inherited, as an IOMemoryMap's.
 */
kern_return_t
is_io_connect_map_memory_into_task(io_connect_t connection,
    uint32_t memory_type, task_t into_task, mach_vm_address_t *address,
    mach_vm_size_t *size, uint32_t flags)
{
	struct vm_object *obj;
	uint64_t len;
	int prot;
	kern_return_t kr;

	if (into_task == TASK_NULL || into_task != current_task())
		return (kIOReturnBadArgument);
	if ((kr = iok_uc_enter(connection)) != kIOReturnSuccess)
		return (kr);
	obj = NULL;
	prot = VM_PROT_READ | VM_PROT_WRITE;
	kr = connection->c.ops->memory == NULL ? kIOReturnBadArgument :
	    connection->c.ops->memory(connection->c.priv, memory_type, &obj,
	    &len, &prot);
	sx_sunlock(&iokit_uc_sx);
	if (kr != kIOReturnSuccess)
		return (kr);
	if (flags & kIOMapReadOnly)
		prot &= ~VM_PROT_WRITE;
	/*
	 * 16K-aligned, as on a Mac (arm64 pages are 16K there): the paravirtual
	 * GPU's host hands such mappings to agxdrm (GEM_USERPTR), whose GPU
	 * pages are 16K.
	 */
	if (mach_vm_map_object(current_map(), address, len, IOK_MAP_MASK,
	    (flags & kIOMapAnywhere) ? VM_FLAGS_ANYWHERE : 0, obj, 0, 0,
	    prot, prot, VM_INHERIT_NONE) != 0) {
		vm_object_deallocate(obj);
		return (kIOReturnVMError);
	}
	*size = round_page(len);
	return (kIOReturnSuccess);
}

kern_return_t
is_io_connect_unmap_memory(io_connect_t connection, uint32_t memory_type,
    task_t into_task, uint32_t address)
{

	return (kIOReturnUnsupported);
}

/* The caller's mapping of memory_type at address goes. */
kern_return_t
is_io_connect_unmap_memory_from_task(io_connect_t connection,
    uint32_t memory_type, task_t from_task, mach_vm_address_t address)
{
	struct vm_object *obj;
	vm_map_entry_t entry;
	vm_map_t map;
	vm_offset_t end;
	uint64_t len;
	int prot;
	kern_return_t kr;

	if (from_task == TASK_NULL || from_task != current_task())
		return (kIOReturnBadArgument);
	if ((kr = iok_uc_enter(connection)) != kIOReturnSuccess)
		return (kr);
	obj = NULL;
	kr = connection->c.ops->memory == NULL ? kIOReturnBadArgument :
	    connection->c.ops->memory(connection->c.priv, memory_type, &obj,
	    &len, &prot);
	sx_sunlock(&iokit_uc_sx);
	if (kr != kIOReturnSuccess)
		return (kr);
	map = current_map();
	end = 0;
	vm_map_lock_read(map);
	if (vm_map_lookup_entry(map, address, &entry) &&
	    entry->start == address &&
	    (entry->eflags & MAP_ENTRY_IS_SUB_MAP) == 0 &&
	    entry->object.vm_object == obj)
		end = entry->end;
	vm_map_unlock_read(map);
	vm_object_deallocate(obj);
	if (end == 0)
		return (kIOReturnBadArgument);
	(void)vm_map_remove(map, address, end);
	return (kIOReturnSuccess);
}

kern_return_t
is_io_connect_add_client(io_connect_t connection, io_connect_t connect_to)
{

	return (kIOReturnUnsupported);
}

kern_return_t
is_io_connect_set_properties(io_connect_t connection,
    io_buf_ptr_t properties, mach_msg_type_number_t propertiesCnt,
    kern_return_t *result)
{

	iok_ool_done(properties);
	*result = kIOReturnUnsupported;
	return (kIOReturnSuccess);
}

kern_return_t
is_io_connect_get_notification_semaphore(io_connect_t connection,
    natural_t notification_type, semaphore_t *semaphore)
{

	return (kIOReturnUnsupported);
}

kern_return_t
is_io_connect_method_scalarI_scalarO(io_connect_t connection,
    uint32_t selector, io_scalar_inband_t input,
    mach_msg_type_number_t inputCnt, io_scalar_inband_t output,
    mach_msg_type_number_t *outputCnt)
{

	return (kIOReturnUnsupported);
}

kern_return_t
is_io_connect_method_scalarI_structureO(io_connect_t connection,
    uint32_t selector, io_scalar_inband_t input,
    mach_msg_type_number_t inputCnt, io_struct_inband_t output,
    mach_msg_type_number_t *outputCnt)
{

	return (kIOReturnUnsupported);
}

kern_return_t
is_io_connect_method_scalarI_structureI(io_connect_t connection,
    uint32_t selector, io_scalar_inband_t input,
    mach_msg_type_number_t inputCnt, io_struct_inband_t inputStruct,
    mach_msg_type_number_t inputStructCnt)
{

	return (kIOReturnUnsupported);
}

kern_return_t
is_io_connect_method_structureI_structureO(io_connect_t connection,
    uint32_t selector, io_struct_inband_t input,
    mach_msg_type_number_t inputCnt, io_struct_inband_t output,
    mach_msg_type_number_t *outputCnt)
{

	return (kIOReturnUnsupported);
}

kern_return_t
is_io_async_method_scalarI_scalarO(io_connect_t connection,
    mach_port_t wake_port, io_async_ref_t reference,
    mach_msg_type_number_t referenceCnt, uint32_t selector,
    io_scalar_inband_t input, mach_msg_type_number_t inputCnt,
    io_scalar_inband_t output, mach_msg_type_number_t *outputCnt)
{

	if (IP_VALID((ipc_port_t)wake_port))
		ipc_port_release_send((ipc_port_t)wake_port);
	return (kIOReturnUnsupported);
}

kern_return_t
is_io_async_method_scalarI_structureO(io_connect_t connection,
    mach_port_t wake_port, io_async_ref_t reference,
    mach_msg_type_number_t referenceCnt, uint32_t selector,
    io_scalar_inband_t input, mach_msg_type_number_t inputCnt,
    io_struct_inband_t output, mach_msg_type_number_t *outputCnt)
{

	if (IP_VALID((ipc_port_t)wake_port))
		ipc_port_release_send((ipc_port_t)wake_port);
	return (kIOReturnUnsupported);
}

kern_return_t
is_io_async_method_scalarI_structureI(io_connect_t connection,
    mach_port_t wake_port, io_async_ref_t reference,
    mach_msg_type_number_t referenceCnt, uint32_t selector,
    io_scalar_inband_t input, mach_msg_type_number_t inputCnt,
    io_struct_inband_t inputStruct, mach_msg_type_number_t inputStructCnt)
{

	if (IP_VALID((ipc_port_t)wake_port))
		ipc_port_release_send((ipc_port_t)wake_port);
	return (kIOReturnUnsupported);
}

kern_return_t
is_io_async_method_structureI_structureO(io_connect_t connection,
    mach_port_t wake_port, io_async_ref_t reference,
    mach_msg_type_number_t referenceCnt, uint32_t selector,
    io_struct_inband_t input, mach_msg_type_number_t inputCnt,
    io_struct_inband_t output, mach_msg_type_number_t *outputCnt)
{

	if (IP_VALID((ipc_port_t)wake_port))
		ipc_port_release_send((ipc_port_t)wake_port);
	return (kIOReturnUnsupported);
}

/* the kext catalogue: there are no kexts */

kern_return_t
is_io_catalog_send_data(mach_port_t main_port, uint32_t flag,
    io_buf_ptr_t inData, mach_msg_type_number_t inDataCnt,
    kern_return_t *result)
{

	iok_ool_done(inData);
	*result = kIOReturnUnsupported;
	return (iok_is_main(main_port) ? kIOReturnSuccess :
	    kIOReturnNotPrivileged);
}

kern_return_t
is_io_catalog_terminate(mach_port_t main_port, uint32_t flag,
    io_name_t name)
{

	return (kIOReturnUnsupported);
}

kern_return_t
is_io_catalog_get_data(mach_port_t main_port, uint32_t flag,
    io_buf_ptr_t *outData, mach_msg_type_number_t *outDataCnt)
{

	return (kIOReturnUnsupported);
}

kern_return_t
is_io_catalog_get_gen_count(mach_port_t main_port, uint32_t *genCount)
{

	CHECK_MAIN(main_port);
	*genCount = 0;
	return (kIOReturnSuccess);
}

kern_return_t
is_io_catalog_module_loaded(mach_port_t main_port, io_name_t name)
{

	CHECK_MAIN(main_port);
	return (kIOReturnSuccess);
}

kern_return_t
is_io_catalog_reset(mach_port_t main_port, uint32_t flag)
{

	return (kIOReturnUnsupported);
}

/* ---- host_get_io_main (mach_host 205) ---- */

/*
 * mach_host.defs skips 205 (it was host_get_io_master); this subsystem has
 * only it, modeled on the generated io_registry_get_root_entry: the host
 * port in, the main port out (a send right, MACH_MSG_TYPE_PORT_SEND).
 */
#define	MIG_RETURN_ERROR(X, code)	{				\
	((mig_reply_error_t *)(X))->RetCode = (code);			\
	((mig_reply_error_t *)(X))->NDR = NDR_record;			\
	return;								\
}

#pragma pack(push, 4)
typedef struct {
	mach_msg_header_t	Head;
	mach_msg_trailer_t	trailer;
} hgim_request_t;

typedef struct {
	mach_msg_header_t	Head;
	mach_msg_body_t		msgh_body;
	mach_msg_port_descriptor_t io_main;
} hgim_reply_t;
#pragma pack(pop)

static void
_Xhost_get_io_main(mach_msg_header_t *InHeadP, mach_msg_header_t *OutHeadP)
{
	hgim_request_t *In0P = (hgim_request_t *)InHeadP;
	hgim_reply_t *OutP = (hgim_reply_t *)OutHeadP;
	host_t host;

	if ((In0P->Head.msgh_bits & MACH_MSGH_BITS_COMPLEX) ||
	    In0P->Head.msgh_size != (mach_msg_size_t)sizeof(mach_msg_header_t))
		{ MIG_RETURN_ERROR(OutP, MIG_BAD_ARGUMENTS); }
	/* in the kernel the request port is the remote one */
	host = convert_port_to_host(In0P->Head.msgh_remote_port);
	if (host == NULL || iokit_main_port == IP_NULL)
		{ MIG_RETURN_ERROR(OutP, KERN_INVALID_ARGUMENT); }
	OutP->io_main.name = (mach_port_t)ipc_port_make_send(iokit_main_port);
	OutP->io_main.disposition = MACH_MSG_TYPE_PORT_SEND;
	OutP->io_main.pad1 = 0;
	OutP->io_main.pad2 = 0;
	OutP->io_main.type = MACH_MSG_PORT_DESCRIPTOR;
	OutP->Head.msgh_bits |= MACH_MSGH_BITS_COMPLEX;
	OutP->Head.msgh_size = (mach_msg_size_t)sizeof(hgim_reply_t);
	OutP->msgh_body.msgh_descriptor_count = 1;
}

static mig_routine_t
iokit_host_server_routine(mach_msg_header_t *InHeadP)
{

	return (InHeadP->msgh_id == 205 ?
	    (mig_routine_t)_Xhost_get_io_main : 0);
}

const struct iokit_host_subsystem {
	mig_server_routine_t	server;
	mach_msg_id_t		start;
	mach_msg_id_t		end;
	unsigned int		maxsize;
	vm_address_t		reserved;
	struct routine_descriptor routine[1];
} iokit_host_subsystem = {
	iokit_host_server_routine,
	205,
	206,
	(mach_msg_size_t)sizeof(hgim_reply_t),
	(vm_address_t)0,
	{
		{ (mig_impl_routine_t)0, (mig_stub_routine_t)_Xhost_get_io_main,
		  1, 0, (routine_arg_descriptor_t)0,
		  (mach_msg_size_t)sizeof(hgim_reply_t) },
	}
};

/* ---- setup ---- */

static void
iokit_init(void *arg __unused)
{

	iokit_root = iok_alloc(IOK_ENTRY, "IORegistryEntry\0");
	strlcpy(iokit_root->e.name, "Root", sizeof(iokit_root->e.name));
	iokit_root->e.props = iokit_value_dict();
	iokit_root->e.id = iokit_next_id++;
	iokit_root->e.live = true;
	TAILQ_INSERT_TAIL(&iokit_entries, iokit_root, e.all);
	iokit_main_port = ipc_port_alloc_kernel();
	if (iokit_main_port != IP_NULL)
		ipc_kobject_set(iokit_main_port, IKO_NULL,
		    IKOT_MASTER_DEVICE);
}
/* after ipc_bootstrap_sysinit (SI_SUB_KLD, SI_ORDER_ANY): ports exist */
SYSINIT(iokit, SI_SUB_KLD + 1, SI_ORDER_FIRST, iokit_init, NULL);

static void
iokit_uninit(void *arg __unused)
{

	iokit_registry_reset();
	if (iokit_main_port != IP_NULL) {
		ipc_kobject_set(iokit_main_port, IKO_NULL, IKOT_NONE);
		ipc_port_dealloc_kernel(iokit_main_port);
		iokit_main_port = IP_NULL;
	}
	sx_xlock(&iokit_sx);
	TAILQ_REMOVE(&iokit_entries, iokit_root, e.all);
	sx_xunlock(&iokit_sx);
	iok_port_drop(iokit_root);
	iok_rele(iokit_root);
	iokit_root = NULL;
}
SYSUNINIT(iokit, SI_SUB_KLD + 1, SI_ORDER_FIRST, iokit_uninit, NULL);
