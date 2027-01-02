/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * IOSurface (IOSurface.kext): IOSurfaceRoot, the service on IOResources
 * (its personality: IOClass IOSurfaceRoot, matched on IOBSD), its user
 * client IOSurfaceRootUserClient for IOSurface.framework, and the
 * surfaces: shared memory with an ID, that any process can look up by ID
 * or by a Mach port and map.
 *
 * The framework's _ioSurfaceConnectInternal finds the service by name
 * (IOServiceNameMatching "IOSurfaceRoot"), sleeping and retrying until it
 * is there, opens connect type 0 (one connection a process), and calls
 * method 13 for the root's limits, which must say version 1.
 *
 * A surface is an OBJT_PHYS object: its pixels (the allocation size, in
 * whole pages) and one more page for the state the framework reads
 * through pointers in the reply (registry ID, seed, flags; timestamps
 * and the detach mode code from STATE_TS on).  Each connection keeps the
 * surfaces it holds and where each is mapped (shared, not inherited); the
 * first hold maps it, the last release unmaps it, if the mapping is still
 * the surface's.
 *
 * The framework has at most one client object for a surface, with its own
 * count of references, and finds it by the surface's ID.  A lookup when it
 * has one gives -1 as the address (it then uses that object); it is no
 * hold of its own, as no release follows for it.  When the object's last
 * reference goes, the framework calls trap 4, still under its lock, and
 * trap 5 out of it (IOSurfaceClientRelease).  From trap 4 on the next
 * lookup makes a new object, and must have the addresses, maybe before the
 * old object's trap 5, which must not take the mapping from the new one.
 * (Each lookup was counted, and either trap took one off: a surface looked
 * up from its port twice while held was "held already" for ever, the next
 * object had no address for its timestamps, and WindowServer crashed on
 * it.)  Trap 5 alone gives a reply back that no object was made from.
 *
 * The reply (methods 0, 4, 34; 3176 bytes) is the framework's client
 * object without its 112-byte header (IOSurfaceClientCreate copies it in
 * at 112): offsets below, from the framework's accessors.  Then 20 plane
 * records of 152 bytes (RP_*): a planar surface (IOSurfacePlaneInfo, up to
 * IOS_MAX_PLANES) has its planes in its one allocation, at their offsets.
 *
 * Methods: 0 create (parent ID; properties in libkern's binary
 * serialization, which IOCFSerialize makes), 4 lookup by ID, 9 set value
 * (accepted, not kept yet), 13 limits, 34 lookup from a port (its name in
 * the caller's space), 35 a port (a send right in the caller's space);
 * settings accepted and not kept (5, 17, 20, 27, 33, 57) and an empty
 * transaction list (61), named below.
 * Traps (IOConnectTrap, Mach trap 100): 0/1 use count (accepted), 2/3
 * lock/unlock (an unlock that may have written bumps the seed), 4 the
 * client object goes, 5 release.  The rest are logged the first time and
 * kIOReturnUnsupported.
 *
 * darwin.ko's own surfaces (darwin_iosurface_create_kernel: a
 * framebuffer's) are held by their owner until darwin_iosurface_release.
 * Ports are mach.ko's darwin.ko object ports (mach_dobj.c): a surface
 * has at most one, which holds it until its last send right goes.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/queue.h>
#include <sys/rwlock.h>
#include <sys/sx.h>
#include <sys/time.h>

#include <vm/vm.h>
#include <vm/vm_param.h>
#include <vm/pmap.h>
#include <vm/vm_extern.h>
#include <vm/vm_map.h>
#include <vm/vm_object.h>
#include <vm/vm_page.h>
#include <vm/vm_pager.h>

#include <machine/vmparam.h>

#include <sys/mach/iokit.h>

#include <compat/darwin/darwin.h>

#define	ENTRY_CLASSES(c)	c "\0IOService\0IORegistryEntry\0"

static MALLOC_DEFINE(M_DARWIN_IOSURFACE, "darwin_iosurface",
    "Darwin IOSurfaces");

/* IOReturn.h */
#define	kIOReturnSuccess	0
#define	kIOReturnNoMemory	0xe00002bd
#define	kIOReturnBadArgument	0xe00002c2
#define	kIOReturnUnsupported	0xe00002c7
#define	kIOReturnBusy		0xe00002d5
#define	kIOReturnNotFound	0xe00002f0

/* methods and traps */
#define	IOS_M_CREATE		0
#define	IOS_M_LOOKUP		4
#define	IOS_M_SET_VALUE		9
#define	IOS_M_LIMITS		13
#define	IOS_M_LOOKUP_PORT	34
#define	IOS_M_MAKE_PORT		35
/*
 * Surface settings this root keeps nothing of yet (each method's name is
 * the IOSurface.framework function that calls it): accepted, as setting
 * them changes nothing these surfaces do.
 */
#define	IOS_M_SET_YCBCR_MATRIX	5	/* IOSurfaceClientSetYCbCrMatrix */
#define	IOS_M_SET_NOTIFY	17	/* IOSurfaceClientSetSurfaceNotify */
#define	IOS_M_SET_PURGEABLE	20	/* ...SetPurgeable: out the old state */
#define	IOS_M_SET_ATTACHMENTS	27	/* ...SetBulkAttachments */
#define	IOS_M_SET_INDEXED_TS	33	/* ...SetIndexedTimestamp */
#define	IOS_M_SET_CV_KEYS	57	/* ...SetCoreVideoBridgedKeys */
/*
 * IOSurfaceClientQueryTransactionList (5 scalars in, 3 out): the
 * surface transactions pending for a list.  None are ever made here
 * (no other transaction method is called), so the list is empty: zeros.
 * WindowServer calls it as it composites, and failed it on every frame.
 */
#define	IOS_M_QUERY_TRANSACTIONS 61
#define	IOS_T_USE_INC		0
#define	IOS_T_USE_DEC		1
#define	IOS_T_LOCK		2
#define	IOS_T_UNLOCK		3
#define	IOS_T_CLIENT_GONE	4
#define	IOS_T_RELEASE		5
#define	IOS_T_SIGNAL_EVENT	10
#define	IOSEV_T_SET_VALUE	7	/* darwin_iosevent.c's */

#define	kIOSurfaceLockReadOnly	0x00000001

/* the reply */
#define	IOS_REPLY_SIZE		3176
#define	R_BASE			0	/* u64: mapping, or -1: held already */
#define	R_STATE			8	/* u64: the state block */
#define	R_TS			16	/* u64: timestamps, detach mode */
#define	R_ID			24	/* u32 */
#define	R_ALLOCSIZE		32	/* u64 */
#define	R_WIDTH			40	/* u64 */
#define	R_HEIGHT		48	/* u64 */
#define	R_BPR			56	/* u64 */
#define	R_OFFSET		64	/* u64: of the pixels in the mapping */
#define	R_FORMAT		72	/* u32 */
#define	R_PLANES		88	/* u32 */
#define	R_BPE			96	/* u16 */
#define	R_ELEMW			98	/* u8 */
#define	R_ELEMH			99	/* u8 */
#define	R_PARENT		112	/* u32 */
#define	R_TRACEID		120	/* u64 */
/*
 * The plane records (R_PLANES of them), from IOSurfaceClientGet*OfPlane:
 * width, height, offset of the plane in the mapping (its base address is
 * the mapping's plus it), bytes per row, size, bytes per element, element
 * width and height.  +108 is a flag that, when 1, gives offset and bytes
 * per row another meaning (compressed planes): always 0 here.
 */
#define	R_PLANE0		136
#define	R_PLANE_SIZE		152
#define	RP_WIDTH		0	/* u64 */
#define	RP_HEIGHT		8	/* u64 */
#define	RP_OFFSET		24	/* u64 */
#define	RP_BPR			32	/* u64 */
#define	RP_SIZE			40	/* u64 */
#define	RP_BPE			48	/* u16 */
#define	RP_ELEMW		50	/* u8 */
#define	RP_ELEMH		51	/* u8 */
#define	IOS_MAX_PLANES		4	/* the reply has room for 20 */
CTASSERT(R_PLANE0 + 20 * R_PLANE_SIZE == IOS_REPLY_SIZE);

/* the state page */
#define	STATE_REGID		0	/* u64 */
#define	STATE_SEED		12	/* u32 */
#define	STATE_USE_COUNTS	24	/* u32 for category 0, then 1 */
/*
 * u8, IOSurfaceClientAllowsPixelSizeCasting: whether a Metal texture may
 * view the pixels with another bytes per pixel (IOGPUMetalTexture refuses
 * one otherwise).  Allowed unless the creator said
 * IOSurfacePixelSizeCastingAllowed = false, as on a Mac.
 */
#define	STATE_SIZE_CASTING	44
#define	STATE_TS		2048	/* R_TS points here */

/* method 13's output */
struct iosurface_limits {
	uint32_t	offset_align;	/* IOSurface(Plane)Offset, PlaneBase */
	uint32_t	bpr_align;	/* IOSurface(Plane)BytesPerRow */
	uint64_t	max_bpr;
	uint64_t	max_width;
	uint64_t	max_height;
	uint8_t		flags;		/* read by timestamps, detach mode */
	uint8_t		pad;
	uint16_t	version;	/* 1 */
	uint32_t	pad2;
};
_Static_assert(sizeof(struct iosurface_limits) == 40, "40 bytes");

#define	IOS_MAX_DIM		16384
#define	IOS_BPR_ALIGN		64	/* rows this file sizes, or resizes */
#define	IOS_BPR_METAL		16	/* rows Metal takes as they are */
#define	IOS_MAX_ALLOC		(1024UL * 1024 * 1024)

/* one plane of a planar surface (IOSurfacePlaneInfo) */
struct darwin_plane {
	uint64_t	width, height, offset, bpr, size;
	uint32_t	bpe, elemw, elemh;
};

struct darwin_surface {
	LIST_ENTRY(darwin_surface) link;
	LIST_ENTRY(darwin_surface) hash;
	uint32_t	nplanes;	/* 0: not planar */
	struct darwin_plane planes[IOS_MAX_PLANES];
	u_int		refs;		/* holders: connections, port, owner */
	uint32_t	id;
	uint32_t	parent;
	uint32_t	format;
	uint32_t	bpe;
	uint32_t	elemw, elemh;
	uint64_t	width, height, bpr, allocsize;
	vm_size_t	datasize;	/* allocsize in 16K blocks */
	vm_object_t	obj;		/* datasize + the state page */
	char		*state;		/* the state page, through the DMAP */
	void		*port;		/* mach_dobj port, or NULL */
};

/* a surface a connection holds, mapped once for all its client objects */
struct darwin_surface_hold {
	LIST_ENTRY(darwin_surface_hold) link;
	struct darwin_surface *s;
	bool		client;		/* the framework has its object */
	u_int		going;		/* objects freed, trap 5 to come */
	vm_offset_t	addr;		/* where it is mapped, or 0 */
	uint32_t	uses[2];	/* its use counts, by category */
};

struct darwin_ios_conn {
	struct vmspace	*vm;		/* the opener's; mappings go there */
	LIST_HEAD(, darwin_surface_hold) holds;
	struct darwin_iosev_conn *ev;	/* its shared events' state */
};

static struct sx darwin_ios_sx;
SX_SYSINIT(darwin_ios, &darwin_ios_sx, "darwin IOSurfaces");
LIST_HEAD(darwin_surface_list, darwin_surface);
static struct darwin_surface_list darwin_surfaces =
    LIST_HEAD_INITIALIZER(darwin_surfaces);
/* the same by ID: every lock, unlock and use of a surface looks it up */
#define	IOS_HASH_SIZE	256
static struct darwin_surface_list darwin_ios_hash[IOS_HASH_SIZE];
#define	IOS_HASH(id)	(&darwin_ios_hash[(id) % IOS_HASH_SIZE])
/* released, to be freed once the lock is let go (darwin_ios_unlock) */
static struct darwin_surface_list darwin_ios_dead =
    LIST_HEAD_INITIALIZER(darwin_ios_dead);
static uint32_t darwin_ios_next_id = 1;
static darwin_seen_t darwin_ios_seen;		/* selectors logged */
static darwin_seen_t darwin_ios_traps_seen;
static darwin_seen_t darwin_ios_bpr_seen;	/* rows rounded up (once) */

static void darwin_ios_no_senders(void *port);
static const struct mach_dobj_ops darwin_ios_port_ops = {
	.name = "IOSurface",
	.no_senders = darwin_ios_no_senders,
};

static struct darwin_surface *
darwin_ios_find(uint32_t id)
{
	struct darwin_surface *s;

	sx_assert(&darwin_ios_sx, SA_XLOCKED);
	LIST_FOREACH(s, IOS_HASH(id), hash)
		if (s->id == id)
			return (s);
	return (NULL);
}

/*
 * Lets the lock go, then frees the surfaces released under it: a video
 * frame's memory is thousands of pages, and every program's surfaces (and
 * the paravirtual GPU's host, for each texture) wait for this one lock.
 */
static void
darwin_ios_unlock(void)
{
	struct darwin_surface_list dead = LIST_HEAD_INITIALIZER(dead);
	struct darwin_surface *s;

	LIST_SWAP(&dead, &darwin_ios_dead, darwin_surface, link);
	sx_xunlock(&darwin_ios_sx);
	while ((s = LIST_FIRST(&dead)) != NULL) {
		LIST_REMOVE(s, link);
		vm_object_deallocate(s->obj);	/* mappings keep their own */
		free(s, M_DARWIN_IOSURFACE);
	}
}

/*
 * The surface's use counts: two 32-bit words of its state page, one for
 * each category (IOSurfaceIncrementUseCount is category 0), the number of
 * clients using it.  IOSurfaceIsInUse is whether they are not both 0, and
 * it is what keeps a pool from handing out a surface someone still needs:
 * a CVPixelBufferPool recycles only surfaces not in use.  With the counts
 * left at 0, CMPhoto decoded every tile of a HEIC wallpaper into ONE
 * surface while the GPU conversions of the tiles before were still to run
 * on it, and the picture came out with its tiles in the wrong places.
 */
static void
darwin_ios_use(struct darwin_surface *s, u_int category, int n)
{
	volatile uint32_t *p = (volatile uint32_t *)(s->state +
	    STATE_USE_COUNTS + 4 * category);

	sx_assert(&darwin_ios_sx, SA_XLOCKED);
	if (n < 0 && *p < (uint32_t)-n)
		*p = 0;
	else
		atomic_add_32(p, n);
}

static void
darwin_ios_rele(struct darwin_surface *s)
{

	sx_assert(&darwin_ios_sx, SA_XLOCKED);
	KASSERT(s->refs > 0, ("darwin_ios_rele: no refs"));
	if (--s->refs > 0)
		return;
	KASSERT(s->port == NULL, ("darwin_ios_rele: a port holds it"));
	LIST_REMOVE(s, link);
	LIST_REMOVE(s, hash);
	LIST_INSERT_HEAD(&darwin_ios_dead, s, link);
}

/* s, made by darwin_ios_alloc, gets its ID and goes in the table. */
static void
darwin_ios_add(struct darwin_surface *s)
{

	sx_assert(&darwin_ios_sx, SA_XLOCKED);
	do {
		s->id = darwin_ios_next_id++;
	} while (s->id == 0 || darwin_ios_find(s->id) != NULL);
	*(uint64_t *)(s->state + STATE_REGID) = s->id;
	LIST_INSERT_HEAD(&darwin_surfaces, s, link);
	LIST_INSERT_HEAD(IOS_HASH(s->id), s, hash);
}

/*
 * A new surface, held once (the caller's), for darwin_ios_add; NULL if no
 * memory.  Without the lock: its memory is zeroed here, 12 MB for a frame
 * of 4K video, and done under the lock everything on the screen waited
 * while Safari started a page's videos.
 */
static struct darwin_surface *
darwin_ios_alloc(uint64_t width, uint64_t height, uint32_t bpe,
    uint64_t bpr, uint64_t allocsize, uint32_t format, uint32_t elemw,
    uint32_t elemh, uint32_t parent)
{
	struct darwin_surface *s;
	vm_page_t m;

	sx_assert(&darwin_ios_sx, SA_UNLOCKED);
	s = malloc(sizeof(*s), M_DARWIN_IOSURFACE, M_WAITOK | M_ZERO);
	s->refs = 1;
	s->parent = parent;
	s->format = format;
	s->bpe = bpe;
	s->elemw = elemw;
	s->elemh = elemh;
	s->width = width;
	s->height = height;
	s->bpr = bpr;
	s->allocsize = allocsize;
	/* the pixels in 16K blocks: the paravirtual GPU's host draws in them */
	s->datasize = roundup2(allocsize, DARWIN_GPU_PAGE);
	s->obj = vm_pager_allocate(OBJT_PHYS, NULL, s->datasize + PAGE_SIZE,
	    VM_PROT_DEFAULT, 0, NULL);
	if (darwin_gpu_pages(s->obj, s->datasize) != 0) {
		vm_object_deallocate(s->obj);
		free(s, M_DARWIN_IOSURFACE);
		return (NULL);
	}
	VM_OBJECT_WLOCK(s->obj);
	m = vm_page_grab(s->obj, atop(s->datasize), VM_ALLOC_ZERO);
	VM_OBJECT_WUNLOCK(s->obj);
	s->state = (char *)PHYS_TO_DMAP(VM_PAGE_TO_PHYS(m));
	memset(s->state, 0, PAGE_SIZE);
	vm_page_valid(m);
	vm_page_xunbusy(m);
	s->state[STATE_SIZE_CASTING] = 1;
	return (s);
}

static void
darwin_ios_reply(struct darwin_surface *s, uint64_t base, uint8_t *r)
{

	memset(r, 0, IOS_REPLY_SIZE);
	*(uint64_t *)(r + R_BASE) = base;
	if (base != (uint64_t)-1) {
		*(uint64_t *)(r + R_STATE) = base + s->datasize;
		*(uint64_t *)(r + R_TS) = base + s->datasize + STATE_TS;
	}
	*(uint32_t *)(r + R_ID) = s->id;
	*(uint64_t *)(r + R_ALLOCSIZE) = s->allocsize;
	*(uint64_t *)(r + R_WIDTH) = s->width;
	*(uint64_t *)(r + R_HEIGHT) = s->height;
	*(uint64_t *)(r + R_BPR) = s->bpr;
	*(uint64_t *)(r + R_OFFSET) = 0;
	*(uint32_t *)(r + R_FORMAT) = s->format;
	*(uint32_t *)(r + R_PLANES) = s->nplanes;
	*(uint16_t *)(r + R_BPE) = s->bpe;
	r[R_ELEMW] = s->elemw;
	r[R_ELEMH] = s->elemh;
	*(uint32_t *)(r + R_PARENT) = s->parent;
	*(uint64_t *)(r + R_TRACEID) = s->id;
	for (uint32_t i = 0; i < s->nplanes; i++) {
		const struct darwin_plane *pl = &s->planes[i];
		uint8_t *p = r + R_PLANE0 + i * R_PLANE_SIZE;

		*(uint64_t *)(p + RP_WIDTH) = pl->width;
		*(uint64_t *)(p + RP_HEIGHT) = pl->height;
		*(uint64_t *)(p + RP_OFFSET) = pl->offset;
		*(uint64_t *)(p + RP_BPR) = pl->bpr;
		*(uint64_t *)(p + RP_SIZE) = pl->size;
		*(uint16_t *)(p + RP_BPE) = pl->bpe;
		p[RP_ELEMW] = pl->elemw;
		p[RP_ELEMH] = pl->elemh;
	}
}

static uint64_t dict_num(const struct iokit_value *d, const char *key,
    uint64_t dflt);

/*
 * Whether format is one not refused before (darwin_ios_create's log line,
 * once a format; the first few formats only).
 */
static bool
darwin_ios_format_first(uint32_t format)
{
	static uint32_t formats[16];
	static u_int n;
	u_int i;

	for (i = 0; i < atomic_load_int(&n) && i < nitems(formats); i++)
		if (formats[i] == format)
			return (false);
	if (n >= nitems(formats))
		return (false);
	i = atomic_fetchadd_int(&n, 1);
	if (i < nitems(formats))
		formats[i] = format;
	return (i < nitems(formats));
}

/*
 * IOSurfacePlaneInfo's planes into pl (at most IOS_MAX_PLANES); their
 * count, or -1 if one is malformed or doesn't fit in alloc bytes (alloc 0:
 * not given, and *allocp is set to the end of the last plane).  On -1,
 * *badp is the plane that was refused (pl[*badp] as far as it was read),
 * or -1 for the allocation.
 */
static int
darwin_ios_planes(const struct iokit_value *planes, struct darwin_plane *pl,
    uint64_t *allocp, int *badp)
{
	uint64_t end = 0, base;
	uint32_t i;

	*badp = -1;
	if (planes->count > IOS_MAX_PLANES)
		return (-1);
	for (i = 0; i < planes->count; i++) {
		const struct iokit_value *d = planes->items[i];
		struct darwin_plane *p = &pl[i];

		*badp = i;
		memset(p, 0, sizeof(*p));
		if (d == NULL || d->type != IOV_DICT)
			return (-1);
		p->width = dict_num(d, "IOSurfacePlaneWidth", 0);
		p->height = dict_num(d, "IOSurfacePlaneHeight", 0);
		p->bpe = dict_num(d, "IOSurfacePlaneBytesPerElement", 1);
		p->elemw = dict_num(d, "IOSurfacePlaneElementWidth", 1);
		p->elemh = dict_num(d, "IOSurfacePlaneElementHeight", 1);
		if (p->width == 0 || p->height == 0 ||
		    p->width > IOS_MAX_DIM || p->height > IOS_MAX_DIM ||
		    p->bpe == 0 || p->bpe > 64 || p->elemw == 0 ||
		    p->elemw > 16 || p->elemh == 0 || p->elemh > 16)
			return (-1);
		p->bpr = dict_num(d, "IOSurfacePlaneBytesPerRow",
		    roundup2(howmany(p->width, p->elemw) * p->bpe,
		    IOS_BPR_ALIGN));
		p->offset = dict_num(d, "IOSurfacePlaneOffset", end);
		p->size = dict_num(d, "IOSurfacePlaneSize",
		    p->bpr * howmany(p->height, p->elemh));
		/*
		 * A plane with a border of extended pixels (VideoToolbox's
		 * decode surfaces: 71 a side for 4K) starts at its base, where
		 * its size is counted from; its offset is pixel (0, 0) inside
		 * it, past the border.  Its end is base + size: offset + size
		 * put a 4K 10-bit frame's chroma past the allocation, and the
		 * decoder had no surface for the Aerial wallpaper.  Without a
		 * base, the plane starts at its offset.
		 */
		base = dict_num(d, "IOSurfacePlaneBase", p->offset);
		if (p->bpr > IOS_MAX_DIM * 64 ||
		    p->bpr < howmany(p->width, p->elemw) * p->bpe ||
		    p->size < p->bpr * howmany(p->height, p->elemh) ||
		    p->offset > IOS_MAX_ALLOC || p->size > IOS_MAX_ALLOC ||
		    base > p->offset || p->offset - base >= p->size)
			return (-1);
		end = MAX(end, base + p->size);
	}
	*badp = -1;		/* (the allocation, if anything) */
	if (*allocp == 0)
		*allocp = end;
	if (*allocp < end)
		return (-1);
	return (planes->count);
}

static struct darwin_surface_hold *
darwin_ios_hold_find(struct darwin_ios_conn *ic, struct darwin_surface *s)
{
	struct darwin_surface_hold *h;

	LIST_FOREACH(h, &ic->holds, link)
		if (h->s == s)
			return (h);
	return (NULL);
}

/*
 * The connection holds s for a client object; *basep: where it is mapped in
 * the caller, or -1 if the framework has the object already.
 */
static int
darwin_ios_hold(struct darwin_ios_conn *ic, struct darwin_surface *s,
    uint64_t *basep)
{
	struct darwin_surface_hold *h;
	vm_map_t map;
	vm_offset_t addr;
	vm_size_t size;
	int rv;

	sx_assert(&darwin_ios_sx, SA_XLOCKED);
	if ((h = darwin_ios_hold_find(ic, s)) != NULL) {
		/* still mapped for an object that is going: the new one's */
		*basep = h->client ? (uint64_t)-1 : h->addr;
		h->client = true;
		return (kIOReturnSuccess);
	}
	if (curproc->p_vmspace != ic->vm)
		return (kIOReturnBadArgument);
	map = &ic->vm->vm_map;
	size = s->datasize + PAGE_SIZE;
	addr = 0;
	vm_object_reference(s->obj);
	/* 16K-aligned, as a Mac's pages */
	rv = vm_map_find(map, s->obj, 0, &addr, size, 0,
	    VMFS_ALIGNED_SPACE(ilog2(DARWIN_GPU_PAGE)),
	    VM_PROT_READ | VM_PROT_WRITE, VM_PROT_READ | VM_PROT_WRITE, 0);
	if (rv != KERN_SUCCESS) {
		vm_object_deallocate(s->obj);
		return (kIOReturnNoMemory);
	}
	(void)vm_map_inherit(map, addr, addr + size, VM_INHERIT_NONE);
	h = malloc(sizeof(*h), M_DARWIN_IOSURFACE, M_WAITOK | M_ZERO);
	h->s = s;
	h->client = true;
	h->addr = addr;
	LIST_INSERT_HEAD(&ic->holds, h, link);
	s->refs++;
	*basep = addr;
	return (kIOReturnSuccess);
}

/* The mapping at h->addr, if it is still the surface's whole one. */
static void
darwin_ios_unmap(struct darwin_ios_conn *ic, struct darwin_surface_hold *h)
{
	vm_map_entry_t entry;
	vm_map_t map;
	vm_size_t size;
	bool ours;

	if (h->addr == 0 || curproc->p_vmspace != ic->vm)
		return;
	map = &ic->vm->vm_map;
	size = h->s->datasize + PAGE_SIZE;
	vm_map_lock(map);
	ours = vm_map_lookup_entry(map, h->addr, &entry) &&
	    entry->start == h->addr && entry->end == h->addr + size &&
	    (entry->eflags & MAP_ENTRY_IS_SUB_MAP) == 0 &&
	    entry->object.vm_object == h->s->obj;
	if (ours)
		(void)vm_map_delete(map, h->addr, h->addr + size);
	vm_map_unlock(map);
	h->addr = 0;
}

/* A client that goes while using the surface uses it no more. */
static void
darwin_ios_end_uses(struct darwin_surface_hold *h)
{
	u_int i;

	for (i = 0; i < nitems(h->uses); i++) {
		darwin_ios_use(h->s, i, -(int)h->uses[i]);
		h->uses[i] = 0;
	}
}

static void
darwin_ios_drop_hold(struct darwin_ios_conn *ic, struct darwin_surface_hold *h,
    bool unmap)
{

	sx_assert(&darwin_ios_sx, SA_XLOCKED);
	if (unmap)
		darwin_ios_unmap(ic, h);
	darwin_ios_end_uses(h);
	LIST_REMOVE(h, link);
	darwin_ios_rele(h->s);
	free(h, M_DARWIN_IOSURFACE);
}

/* ---- the user client ---- */

static int
darwin_ios_open(void *arg __unused, uint32_t type, struct proc *p,
    void **privp)
{
	struct darwin_ios_conn *ic;

	if (type != 0)
		return (kIOReturnBadArgument);
	ic = malloc(sizeof(*ic), M_DARWIN_IOSURFACE, M_WAITOK | M_ZERO);
	ic->vm = p->p_vmspace;
	LIST_INIT(&ic->holds);
	ic->ev = darwin_iosev_conn_new(ic->vm);
	*privp = ic;
	return (kIOReturnSuccess);
}

/* Closed (the process went, or darwin.ko unloads): mappings stay. */
static void
darwin_ios_close(void *priv)
{
	struct darwin_ios_conn *ic = priv;
	struct darwin_surface_hold *h;

	sx_xlock(&darwin_ios_sx);
	while ((h = LIST_FIRST(&ic->holds)) != NULL)
		darwin_ios_drop_hold(ic, h, false);
	darwin_ios_unlock();
	darwin_iosev_conn_close(ic->ev);
	free(ic, M_DARWIN_IOSURFACE);
}

static uint64_t
dict_num(const struct iokit_value *d, const char *key, uint64_t dflt)
{
	const struct iokit_value *v;

	v = iokit_value_dict_get(d, key);
	if (v == NULL || v->type != IOV_NUMBER)
		return (dflt);
	return (v->num);
}

/* method 0: a surface from IOSurfaceCreate's properties */
static int
darwin_ios_create(struct darwin_ios_conn *ic, struct iokit_call *c)
{
	struct iokit_value *props;
	const struct iokit_value *planes;
	struct darwin_plane pl[IOS_MAX_PLANES];
	const struct iokit_value *cast;
	struct darwin_surface *s;
	uint64_t width, height, bpe, bpr, alloc, elemw, elemh, base;
	uint32_t format, parent;
	int kr, np = 0;
	bool casting;

	if (c->scalar_in_cnt < 1 || c->struct_out_size < IOS_REPLY_SIZE ||
	    c->struct_in == NULL || c->struct_in_size == 0)
		return (kIOReturnBadArgument);
	props = iokit_value_unserialize(c->struct_in, c->struct_in_size);
	if (props == NULL || props->type != IOV_DICT) {
		if (props != NULL)
			iokit_value_rele(props);
		return (kIOReturnBadArgument);
	}
	parent = (uint32_t)c->scalar_in[0];
	width = dict_num(props, "IOSurfaceWidth", 0);
	height = dict_num(props, "IOSurfaceHeight", 0);
	bpe = dict_num(props, "IOSurfaceBytesPerElement", 1);
	elemw = dict_num(props, "IOSurfaceElementWidth", 1);
	elemh = dict_num(props, "IOSurfaceElementHeight", 1);
	format = (uint32_t)dict_num(props, "IOSurfacePixelFormat", 0);
	cast = iokit_value_dict_get(props, "IOSurfacePixelSizeCastingAllowed");
	casting = cast == NULL || (cast->type == IOV_BOOL ? cast->b :
	    cast->type == IOV_NUMBER ? cast->num != 0 : true);
	if (elemw == 0 || elemh == 0 || bpe == 0 || bpe > 64 ||
	    elemw > 16 || elemh > 16) {
		iokit_value_rele(props);
		return (kIOReturnBadArgument);
	}
	/*
	 * A planar surface (CMPhoto's YCbCr tiles of a HEIC image, the
	 * first-boot wallpaper): its planes lie in the one allocation, each
	 * at its offset; the surface's own rows and elements are what the
	 * properties say, or nothing (0).
	 */
	planes = iokit_value_dict_get(props, "IOSurfacePlaneInfo");
	if (planes != NULL && planes->type == IOV_ARRAY && planes->count > 0) {
		uint32_t count = planes->count;
		int bad = -1;
		char plane_keys[384];

		alloc = dict_num(props, "IOSurfaceAllocSize", 0);
		np = darwin_ios_planes(planes, pl, &alloc, &bad);
		bpr = dict_num(props, "IOSurfaceBytesPerRow", 0);
		/*
		 * The numbers each plane's dictionary has, for the refusal's
		 * log line below (its keys are what darwin_ios_planes may be
		 * missing)
		 */
		plane_keys[0] = '\0';
		if (np < 0) {
			size_t o = 0;

			for (uint32_t i = 0; i < count && i < IOS_MAX_PLANES; i++) {
				const struct iokit_value *d = planes->items[i];

				if (d == NULL || d->type != IOV_DICT)
					continue;
				o += snprintf(plane_keys + o,
				    o < sizeof(plane_keys) ? sizeof(plane_keys) - o : 0,
				    "%s%u:", i ? " | " : "", i);
				for (uint32_t k = 0; k + 1 < 2 * d->count &&
				    o < sizeof(plane_keys); k += 2) {
					const struct iokit_value *kv = d->items[k];
					const struct iokit_value *vv = d->items[k + 1];

					if (kv == NULL || kv->str == NULL ||
					    vv == NULL || vv->type != IOV_NUMBER)
						continue;
					o += snprintf(plane_keys + o,
					    sizeof(plane_keys) - o, " %s=%ju",
					    kv->str + (strncmp(kv->str,
					    "IOSurfacePlane", 14) == 0 ? 14 : 0),
					    (uintmax_t)vv->num);
				}
			}
		}
		/* (planes is props': count is taken before it goes) */
		iokit_value_rele(props);
		if (np < 0) {
			/*
			 * Once a format: the Aerial wallpaper's decoder asked
			 * for its 10-bit surfaces 856 times a minute.
			 */
			if (darwin_ios_format_first(format)) {
				if (bad < 0) {
					darwin_log("darwin: IOSurface: pid %d "
					    "(%s): planar surface (%u planes, "
					    "format %#x) refused: more than %d "
					    "planes, or past its allocation "
					    "(%ju)\n", curproc->p_pid,
					    curproc->p_comm, count, format,
					    IOS_MAX_PLANES, (uintmax_t)alloc);
					for (int i = 0; i < (int)count &&
					    i < IOS_MAX_PLANES; i++)
						darwin_log("darwin: IOSurface:   "
						    "plane %d %jux%ju, %ju a row, "
						    "%ju at %ju\n", i,
						    (uintmax_t)pl[i].width,
						    (uintmax_t)pl[i].height,
						    (uintmax_t)pl[i].bpr,
						    (uintmax_t)pl[i].size,
						    (uintmax_t)pl[i].offset);
					darwin_log("darwin: IOSurface:   %s\n",
					    plane_keys);
				} else
					darwin_log("darwin: IOSurface: pid %d "
					    "(%s): planar surface (%u planes, "
					    "format %#x) refused: plane %d %jux%ju,"
					    " %u bytes an element of %ux%u, %ju "
					    "a row, %ju at %ju\n",
					    curproc->p_pid, curproc->p_comm,
					    count, format, bad,
					    (uintmax_t)pl[bad].width,
					    (uintmax_t)pl[bad].height,
					    pl[bad].bpe, pl[bad].elemw,
					    pl[bad].elemh,
					    (uintmax_t)pl[bad].bpr,
					    (uintmax_t)pl[bad].size,
					    (uintmax_t)pl[bad].offset);
			}
			return (kIOReturnBadArgument);
		}
		if (width == 0 || height == 0 || width > IOS_MAX_DIM ||
		    height > IOS_MAX_DIM || bpr > IOS_MAX_DIM * 64 ||
		    alloc == 0 || alloc > IOS_MAX_ALLOC)
			return (kIOReturnBadArgument);
	} else {
		/*
		 * Rows the client sized itself are kept when Metal can take
		 * them (16-byte aligned): not every client reads them back.
		 * The code that unpacks an image into a surface asks for 32
		 * bytes' multiples and writes with what it asked for; its
		 * 1056 made 1088 here, Safari's Start Page pictures (and any
		 * other image as wide) were slanted strips.
		 *
		 * Others are rounded up to the alignment method 13 gives,
		 * and the allocation grows to hold them.  Metal refuses a
		 * texture on such an IOSurface, and the refusal aborts the
		 * process: WebKit's GPU process, which does read them back
		 * (IOSurfaceGetBytesPerRow), died on one 136 bytes across,
		 * seven times in a minute, and its pages flickered and went
		 * blank as it restarted.
		 */
		bpr = dict_num(props, "IOSurfaceBytesPerRow",
		    roundup2(howmany(width, elemw) * bpe, IOS_BPR_ALIGN));
		if (bpr % IOS_BPR_METAL != 0) {
			if (darwin_first_seen(darwin_ios_bpr_seen, 0))
				darwin_log("darwin: IOSurface: pid %d (%s): "
				    "bytes per row %ju rounded up to %ju\n",
				    curproc->p_pid, curproc->p_comm,
				    (uintmax_t)bpr,
				    (uintmax_t)roundup2(bpr, IOS_BPR_ALIGN));
			bpr = roundup2(bpr, IOS_BPR_ALIGN);
		}
		alloc = MAX(dict_num(props, "IOSurfaceAllocSize", 0),
		    bpr * howmany(height, elemh));
		iokit_value_rele(props);
		if (width == 0 || height == 0 || width > IOS_MAX_DIM ||
		    height > IOS_MAX_DIM || bpr > IOS_MAX_DIM * 64 ||
		    bpr < howmany(width, elemw) * bpe ||
		    alloc < bpr * howmany(height, elemh) ||
		    alloc > IOS_MAX_ALLOC)
			return (kIOReturnBadArgument);
	}

	s = darwin_ios_alloc(width, height, bpe, bpr, alloc, format, elemw,
	    elemh, parent);
	if (s == NULL)
		return (kIOReturnNoMemory);
	s->nplanes = np;
	memcpy(s->planes, pl, np * sizeof(pl[0]));
	s->state[STATE_SIZE_CASTING] = casting;
	sx_xlock(&darwin_ios_sx);
	darwin_ios_add(s);
	kr = darwin_ios_hold(ic, s, &base);
	if (kr == kIOReturnSuccess)
		darwin_ios_reply(s, base, c->struct_out);
	darwin_ios_rele(s);		/* the hold has it now, or nobody */
	darwin_ios_unlock();
	if (kr != kIOReturnSuccess)
		return (kr);
	c->struct_out_size = IOS_REPLY_SIZE;
	c->scalar_out_cnt = 0;
	return (kIOReturnSuccess);
}

/* methods 4 and 34: s held by the caller, its reply */
static int
darwin_ios_lookup(struct darwin_ios_conn *ic, struct darwin_surface *s,
    struct iokit_call *c)
{
	uint64_t base;
	int kr;

	sx_assert(&darwin_ios_sx, SA_XLOCKED);
	if (s == NULL)
		return (kIOReturnNotFound);
	if ((kr = darwin_ios_hold(ic, s, &base)) != kIOReturnSuccess)
		return (kr);
	darwin_ios_reply(s, base, c->struct_out);
	c->struct_out_size = IOS_REPLY_SIZE;
	c->scalar_out_cnt = 0;
	return (kIOReturnSuccess);
}

/* The send right's name for s's port, made if it has none. */
static uint32_t
darwin_ios_port_locked(struct darwin_surface *s)
{

	sx_assert(&darwin_ios_sx, SA_XLOCKED);
	if (s->port == NULL) {
		s->port = mach_dobj_port_alloc(s, &darwin_ios_port_ops);
		if (s->port == NULL)
			return (0);
		s->refs++;		/* the port's */
	}
	return (mach_dobj_copyout_send(s->port));
}

static void
darwin_ios_no_senders(void *port)
{
	struct darwin_surface *s;

	sx_xlock(&darwin_ios_sx);
	LIST_FOREACH(s, &darwin_surfaces, link)
		if (s->port == port)
			break;
	if (s != NULL && mach_dobj_senders(port) == 0) {
		mach_dobj_port_destroy(port);
		s->port = NULL;
		darwin_ios_rele(s);
	}
	darwin_ios_unlock();
}

static int
darwin_ios_method(void *priv, struct iokit_call *c)
{
	struct darwin_ios_conn *ic = priv;
	struct iosurface_limits lim;
	struct darwin_surface *s;
	uint32_t name;
	int kr;

	switch (c->selector) {
	case IOS_M_CREATE:
		return (darwin_ios_create(ic, c));
	case IOS_M_LOOKUP:
		if (c->scalar_in_cnt < 1 || c->struct_out_size < IOS_REPLY_SIZE)
			return (kIOReturnBadArgument);
		sx_xlock(&darwin_ios_sx);
		kr = darwin_ios_lookup(ic,
		    darwin_ios_find((uint32_t)c->scalar_in[0]), c);
		darwin_ios_unlock();
		return (kr);
	case IOS_M_LOOKUP_PORT:
		if (c->scalar_in_cnt < 1 || c->struct_out_size < IOS_REPLY_SIZE)
			return (kIOReturnBadArgument);
		sx_xlock(&darwin_ios_sx);
		s = mach_dobj_lookup((uint32_t)c->scalar_in[0],
		    &darwin_ios_port_ops, NULL);
		kr = darwin_ios_lookup(ic, s, c);
		darwin_ios_unlock();
		return (kr);
	case IOS_M_MAKE_PORT:
		if (c->scalar_in_cnt < 1 || c->scalar_out_cnt < 1)
			return (kIOReturnBadArgument);
		sx_xlock(&darwin_ios_sx);
		s = darwin_ios_find((uint32_t)c->scalar_in[0]);
		name = s != NULL ? darwin_ios_port_locked(s) : 0;
		darwin_ios_unlock();
		if (s == NULL)
			return (kIOReturnNotFound);
		if (name == 0)
			return (kIOReturnNoMemory);
		c->scalar_out[0] = name;
		c->scalar_out_cnt = 1;
		c->struct_out_size = 0;
		return (kIOReturnSuccess);
	case IOS_M_SET_VALUE:
	case IOS_M_SET_YCBCR_MATRIX:
	case IOS_M_SET_NOTIFY:
	case IOS_M_SET_ATTACHMENTS:
	case IOS_M_SET_INDEXED_TS:
	case IOS_M_SET_CV_KEYS:
		c->scalar_out_cnt = 0;
		c->struct_out_size = 0;
		return (kIOReturnSuccess);
	case IOS_M_SET_PURGEABLE:		/* was non-volatile (0) */
	case IOS_M_QUERY_TRANSACTIONS:		/* nothing pending */
		memset(c->scalar_out, 0, c->scalar_out_cnt * sizeof(uint64_t));
		c->struct_out_size = 0;
		return (kIOReturnSuccess);
	case IOS_M_LIMITS:
		if (c->struct_out_size < sizeof(lim))
			return (kIOReturnBadArgument);
		memset(&lim, 0, sizeof(lim));
		lim.offset_align = PAGE_SIZE;
		lim.bpr_align = IOS_BPR_ALIGN;
		lim.max_width = IOS_MAX_DIM;
		lim.max_height = IOS_MAX_DIM;
		lim.max_bpr = IOS_MAX_DIM * 64;
		lim.version = 1;
		memcpy(c->struct_out, &lim, sizeof(lim));
		c->struct_out_size = sizeof(lim);
		c->scalar_out_cnt = 0;
		c->ool_out_size = 0;
		return (kIOReturnSuccess);
	}
	/* IOSurfaceSharedEvent's (darwin_iosevent.c) */
	if ((kr = darwin_iosev_method(ic->ev, c)) != -1)
		return (kr);
	if (darwin_first_seen(darwin_ios_seen, c->selector))
		darwin_log("darwin: IOSurfaceRootUserClient: pid %d (%s) method "
		    "%u not implemented: scalars %u in %u out, struct %u in %u "
		    "out, ool %ju in %ju out\n", curproc->p_pid,
		    curproc->p_comm, c->selector, c->scalar_in_cnt,
		    c->scalar_out_cnt, c->struct_in_size, c->struct_out_size,
		    (uintmax_t)c->ool_in_size, (uintmax_t)c->ool_out_size);
	return (kIOReturnUnsupported);
}

static int
darwin_ios_trap(void *priv, uint32_t index, const uint64_t *args)
{
	struct darwin_ios_conn *ic = priv;
	struct darwin_surface_hold *h;
	struct darwin_surface *s;
	uint32_t seed;
	int kr;

	switch (index) {
	case IOS_T_USE_INC:
	case IOS_T_USE_DEC:
		/*
		 * (surface ID, category 0 or 1): the client's own count of
		 * the category went from 0 to 1, or back to 0.  The
		 * surface's counts, over all clients, are in its state
		 * page, where IOSurfaceIsInUse reads them.
		 */
		if (args[1] > 1)
			return (kIOReturnBadArgument);
		sx_xlock(&darwin_ios_sx);
		kr = kIOReturnNotFound;
		if ((s = darwin_ios_find((uint32_t)args[0])) != NULL &&
		    (h = darwin_ios_hold_find(ic, s)) != NULL) {
			kr = kIOReturnSuccess;
			if (index == IOS_T_USE_INC) {
				h->uses[args[1]]++;
				darwin_ios_use(s, args[1], 1);
			} else if (h->uses[args[1]] != 0) {
				h->uses[args[1]]--;
				darwin_ios_use(s, args[1], -1);
			}
		}
		darwin_ios_unlock();
		return (kr);
	case IOS_T_LOCK:
	case IOS_T_UNLOCK:
		/* the GPU's work on it (the paravirtual host draws into and
		 * reads the surface's own memory) ends before the CPU's
		 * begins */
		if (index == IOS_T_LOCK)
			darwin_pvgpu_cpu_access();
		sx_xlock(&darwin_ios_sx);
		s = darwin_ios_find((uint32_t)args[0]);
		if (s == NULL) {
			darwin_ios_unlock();
			return (kIOReturnNotFound);
		}
		if (index == IOS_T_UNLOCK &&
		    (args[1] & kIOSurfaceLockReadOnly) == 0)
			atomic_add_32((uint32_t *)(s->state + STATE_SEED), 1);
		seed = *(volatile uint32_t *)(s->state + STATE_SEED);
		darwin_ios_unlock();
		if (args[2] != 0 &&
		    copyout(&seed, (void *)(uintptr_t)args[2], sizeof(seed)))
			return (kIOReturnBadArgument);
		return (kIOReturnSuccess);
	case IOS_T_CLIENT_GONE:
	case IOS_T_RELEASE:
		/* (surface ID): one after the other, see the top */
		sx_xlock(&darwin_ios_sx);
		kr = kIOReturnNotFound;
		if ((s = darwin_ios_find((uint32_t)args[0])) != NULL &&
		    (h = darwin_ios_hold_find(ic, s)) != NULL) {
			kr = kIOReturnSuccess;
			if (index == IOS_T_CLIENT_GONE) {
				if (h->client) {
					h->client = false;
					h->going++;
					darwin_ios_end_uses(h);
				}
			} else {
				if (h->going > 0)
					h->going--;
				else
					h->client = false;
				if (!h->client && h->going == 0)
					darwin_ios_drop_hold(ic, h, true);
				else	/* it stays, for another object */
					kr = kIOReturnBusy;
			}
		}
		darwin_ios_unlock();
		return (kr);
	case IOS_T_SIGNAL_EVENT: {
		/*
		 * IOSurfaceSignalEvent(surface, event, value, options):
		 * (surface ID, options, the event's port name, value).
		 * The shared event gets the value when the surface's
		 * pending work is done: CoreAnimation tells whoever waits
		 * for a layer's surface so (the Language Chooser logged
		 * "IOSurfaceSignalEvent err=0xe00002c7" for each).  The
		 * work is the GPU's, which is waited for here; then the
		 * event is signaled as setSignaledValue: does.
		 */
		uint64_t ev[2] = { args[2], args[3] };

		sx_xlock(&darwin_ios_sx);
		s = darwin_ios_find((uint32_t)args[0]);
		darwin_ios_unlock();
		if (s == NULL)
			return (kIOReturnNotFound);
		darwin_pvgpu_cpu_access();
		kr = darwin_iosev_trap(ic->ev, IOSEV_T_SET_VALUE, ev);
		return (kr == -1 ? kIOReturnUnsupported : kr);
	}
	}
	if ((kr = darwin_iosev_trap(ic->ev, index, args)) != -1)
		return (kr);
	if (darwin_first_seen(darwin_ios_traps_seen, index))
		darwin_log("darwin: IOSurfaceRootUserClient: pid %d (%s) trap "
		    "%u not implemented\n", curproc->p_pid, curproc->p_comm,
		    index);
	return (kIOReturnUnsupported);
}

static const struct iokit_uc_ops darwin_ios_ops = {
	.open = darwin_ios_open,
	.close = darwin_ios_close,
	.method = darwin_ios_method,
	.trap = darwin_ios_trap,
};

/* ---- darwin.ko's own surfaces ---- */

struct darwin_surface *
darwin_iosurface_create_kernel(uint32_t width, uint32_t height, uint32_t bpe,
    uint32_t format)
{
	struct darwin_surface *s;
	uint64_t bpr;

	bpr = roundup2((uint64_t)width * bpe, IOS_BPR_ALIGN);
	s = darwin_ios_alloc(width, height, bpe, bpr, bpr * height, format,
	    1, 1, 0);
	if (s != NULL) {
		sx_xlock(&darwin_ios_sx);
		darwin_ios_add(s);
		darwin_ios_unlock();
	}
	return (s);
}

void
darwin_iosurface_release(struct darwin_surface *s)
{

	sx_xlock(&darwin_ios_sx);
	darwin_ios_rele(s);
	darwin_ios_unlock();
}

/*
 * Surface id's memory (its data pages, without the state page),
 * referenced for the caller, and its shape {width, height, bytes per row,
 * pixel format}; false if there is no such surface.  For the paravirtual
 * GPU's host, which draws into the surfaces the guest's textures are on.
 */
bool
darwin_iosurface_object(uint32_t id, uint32_t plane, struct vm_object **objp,
    vm_size_t *sizep, uint64_t shape[5])
{
	struct darwin_surface *s;

	sx_xlock(&darwin_ios_sx);
	if ((s = darwin_ios_find(id)) != NULL &&
	    (plane == 0 || plane < s->nplanes)) {
		vm_object_reference(s->obj);
		*objp = s->obj;
		*sizep = s->datasize;
		if (s->nplanes != 0) {
			/* a plane of a planar surface: its own shape */
			shape[0] = s->planes[plane].width;
			shape[1] = s->planes[plane].height;
			shape[2] = s->planes[plane].bpr;
			shape[4] = s->planes[plane].offset;
		} else {
			shape[0] = s->width;
			shape[1] = s->height;
			shape[2] = s->bpr;
			shape[4] = 0;
		}
		shape[3] = s->format;
	} else
		s = NULL;
	darwin_ios_unlock();
	return (s != NULL);
}

/*
 * The surface whose memory obj is, described into buf (its id, pixel
 * format, size, rows and planes); false if obj is no surface's.  For the
 * fault log: a client reading past a surface's end faults at the end of
 * its mapping (the data, then the state page).
 */
bool
darwin_iosurface_describe(struct vm_object *obj, char *buf, size_t len)
{
	struct darwin_surface *s;
	char fcc[5];
	size_t n;
	uint32_t i;
	int c;

	sx_xlock(&darwin_ios_sx);
	LIST_FOREACH(s, &darwin_surfaces, link)
		if (s->obj == obj)
			break;
	if (s != NULL) {
		for (i = 0; i < 4; i++) {
			c = (s->format >> (24 - 8 * i)) & 0xff;
			fcc[i] = c >= 0x20 && c < 0x7f ? c : '.';
		}
		fcc[4] = '\0';
		n = snprintf(buf, len, "IOSurface %u (parent %u) format %#x "
		    "'%s' %jux%ju bpe %u elem %ux%u bpr %ju alloc %ju data %ju",
		    s->id, s->parent, s->format, fcc, (uintmax_t)s->width,
		    (uintmax_t)s->height, s->bpe, s->elemw, s->elemh,
		    (uintmax_t)s->bpr, (uintmax_t)s->allocsize,
		    (uintmax_t)s->datasize);
		for (i = 0; i < s->nplanes && n < len; i++)
			n += snprintf(buf + n, len - n, "; plane %u %jux%ju "
			    "bpe %u elem %ux%u offset %ju bpr %ju size %ju", i,
			    (uintmax_t)s->planes[i].width,
			    (uintmax_t)s->planes[i].height, s->planes[i].bpe,
			    s->planes[i].elemw, s->planes[i].elemh,
			    (uintmax_t)s->planes[i].offset,
			    (uintmax_t)s->planes[i].bpr,
			    (uintmax_t)s->planes[i].size);
	}
	darwin_ios_unlock();
	return (s != NULL);
}

/* A send right to s's port in the caller's space: its name, or 0. */
uint32_t
darwin_iosurface_port(struct darwin_surface *s)
{
	uint32_t name;

	sx_xlock(&darwin_ios_sx);
	name = darwin_ios_port_locked(s);
	darwin_ios_unlock();
	return (name);
}

/* IOSurfaceRoot under res (IOResources). */
void
darwin_iosurface_init(struct iokit_object *res)
{
	struct iokit_object *root;

	root = iokit_entry_create(ENTRY_CLASSES("IOSurfaceRoot"),
	    "IOSurfaceRoot");
	iokit_entry_set_property(root, "IOClass",
	    iokit_value_string("IOSurfaceRoot"));
	iokit_entry_set_property(root, "IOProviderClass",
	    iokit_value_string("IOResources"));
	iokit_entry_set_property(root, "IOMatchCategory",
	    iokit_value_string("IOSurfaceRoot"));
	iokit_entry_set_property(root, "CFBundleIdentifier",
	    iokit_value_string("com.apple.iokit.IOSurface"));
	iokit_entry_set_userclient(root, "IOSurfaceRootUserClient",
	    &darwin_ios_ops, NULL);
	iokit_entry_attach(root, res, IOKIT_PLANE_SERVICE);
}

/*
 * After iokit_registry_reset has closed the connections and the owners
 * have released theirs: the ports go (their rights dead), and with them
 * the surfaces.
 */
void
darwin_iosurface_fini(void)
{
	struct darwin_surface *s, *tmp;

	sx_xlock(&darwin_ios_sx);
	LIST_FOREACH_SAFE(s, &darwin_surfaces, link, tmp) {
		if (s->port != NULL) {
			mach_dobj_port_destroy(s->port);
			s->port = NULL;
			darwin_ios_rele(s);
		}
	}
	if (!LIST_EMPTY(&darwin_surfaces))
		printf("darwin: IOSurface: surfaces still held at unload\n");
	darwin_ios_unlock();
	darwin_iosev_fini();
	mach_dobj_drain();	/* no no-senders handler of ours still runs */
}
