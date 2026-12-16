/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * IOHIDSystem, the event system service WindowServer opens first
 * (IOHIDFamily's IOHIDSystem.cpp and IOHIDUserClient.cpp): an entry under
 * IOResources whose user clients mach.ko hands here (iokit.c,
 * iokit_entry_set_userclient).
 *
 * SkyLight's setup: IOServiceOpen with kIOHIDServerConnectType (0), then
 * createShmem (method 0), setEventsEnable (1), IOConnectMapMemory of
 * kIOHIDGlobalMemory (0) and IOConnectSetNotificationPort.  The memory is
 * IOHIDShared.h's EvOffsets and EvGlobals, version 4, laid out as Apple's
 * SDK has them (offsets below), and filled as initShmem fills it: the low
 * level event queue linked in a ring, empty (head = tail = 1), the wait
 * cursor settings, event numbers from 13.  One shared memory for all
 * clients, as IOHIDSystem has one globalMemory.
 *
 * The rest of the server client's methods are taken and mostly
 * remembered or ignored: there is no cursor or event source yet, so no
 * event is ever queued and the notification port (mach.ko keeps it) is
 * never sent to.  kIOHIDParamConnectType (1) opens once the memory
 * exists, as xnu's; its methods 3-11 are accepted the same way.
 * kIOHIDEventSystemConnectType (3) is unsupported.  A method this doesn't
 * know is logged and kIOReturnUnsupported.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/mutex.h>
#include <sys/proc.h>
#include <sys/rwlock.h>
#include <sys/time.h>

#include <vm/vm.h>
#include <vm/vm_param.h>
#include <vm/pmap.h>
#include <vm/vm_extern.h>
#include <vm/vm_kern.h>
#include <vm/vm_object.h>
#include <vm/vm_page.h>
#include <vm/vm_pager.h>

#include <sys/mach/iokit.h>

#include <compat/darwin/darwin.h>

#define	ENTRY_CLASSES(c)	c "\0IOService\0IORegistryEntry\0"

/* IOReturn.h */
#define	kIOReturnSuccess	0
#define	kIOReturnBadArgument	0xe00002c2
#define	kIOReturnUnsupported	0xe00002c7
#define	kIOReturnNotOpen	0xe00002cd

/* IOHIDShared.h */
#define	kIOHIDServerConnectType		0
#define	kIOHIDParamConnectType		1
#define	kIOHIDGlobalMemory		0
#define	kIOHIDCurrentShmemVersion	4

/*
 * EvOffsets (8 bytes), then EvGlobals (23264): offsets in EvGlobals, from
 * the SDK's IOHIDShared.h built for arm64.
 */
#define	EVO_GLOBALS_OFFSET	0	/* EvOffsets.evGlobalsOffset */
#define	EVG_BASE		8
#define	EVG_SIZE		23264
#define	EVG_ENUM		4
#define	EVG_EVENTFLAGS		12
#define	EVG_WORKBOUNDS		28	/* IOGBounds: minx, maxx, miny, maxy */
#define	EVG_VERSION		44
#define	EVG_STRUCTSIZE		48
#define	EVG_LASTFRAME		52
#define	EVG_WAITCURSORENABLED	205
#define	EVG_GLOBALWAITCURSOR	206
#define	EVG_WAITTHRESHOLD	208
#define	EVG_LLEHEAD		212
#define	EVG_LLETAIL		216
#define	EVG_LLELAST		220
#define	EVG_LLEQ		224
#define	LLEQSIZE		240
#define	NXEQ_SIZE		96	/* NXEQElement */
#define	NXEQ_NEXT		0
#define	SHMEM_SIZE		(EVG_BASE + EVG_SIZE)

#define	INITEVENTNUM		13	/* ev_private.h */
#define	EV_MAXCURSOR		3
#define	EV_TICKS_PER_SEC	(1000 / 16)
#define	SCREENTOKEN		256
#define	EV_MAX_SCREENS		32

static MALLOC_DEFINE(M_DARWIN_HID, "darwin_hid", "Darwin IOHIDSystem");

static struct mtx darwin_hid_mtx;
MTX_SYSINIT(darwin_hid, &darwin_hid_mtx, "darwin IOHIDSystem", MTX_DEF);
static vm_object_t darwin_hid_obj;
static char *darwin_hid_kva;
static vm_size_t darwin_hid_size;
static bool darwin_hid_open;		/* eventsOpen: createShmem was called */
static uint32_t darwin_hid_screens;	/* registered virtual displays */

struct darwin_hid_conn {
	uint32_t	type;
};

#define	SHM32(off)	(*(volatile int32_t *)(darwin_hid_kva + (off)))
#define	EVG32(off)	SHM32(EVG_BASE + (off))

/* initShmem: clean keeps no event flags. */
static void
darwin_hid_shmem_init(bool clean)
{
	int32_t flags;
	int i;

	mtx_assert(&darwin_hid_mtx, MA_OWNED);
	flags = clean ? 0 : EVG32(EVG_EVENTFLAGS);
	memset(darwin_hid_kva, 0, SHMEM_SIZE);
	SHM32(EVO_GLOBALS_OFFSET) = EVG_BASE;
	EVG32(EVG_VERSION) = kIOHIDCurrentShmemVersion;
	EVG32(EVG_STRUCTSIZE) = EVG_SIZE;
	darwin_hid_kva[EVG_BASE + EVG_WAITCURSORENABLED] = 1;
	darwin_hid_kva[EVG_BASE + EVG_GLOBALWAITCURSOR] = 1;
	EVG32(EVG_LASTFRAME) = EV_MAXCURSOR;
	EVG32(EVG_WAITTHRESHOLD) = (12 * EV_TICKS_PER_SEC) / 10;
	EVG32(EVG_ENUM) = INITEVENTNUM;
	EVG32(EVG_EVENTFLAGS) = flags;
	for (i = 0; i < LLEQSIZE; i++)
		EVG32(EVG_LLEQ + i * NXEQ_SIZE + NXEQ_NEXT) =
		    i == LLEQSIZE - 1 ? 0 : i + 1;
	EVG32(EVG_LLELAST) = 0;
	EVG32(EVG_LLEHEAD) = 1;
	EVG32(EVG_LLETAIL) = 1;
}

static int
darwin_hid_uc_open(void *arg __unused, uint32_t type, struct proc *p,
    void **privp)
{
	struct darwin_hid_conn *hc;

	switch (type) {
	case kIOHIDServerConnectType:
		break;
	case kIOHIDParamConnectType:
		if (!atomic_load_bool(&darwin_hid_open))
			return (kIOReturnNotOpen);
		break;
	default:
		return (kIOReturnUnsupported);
	}
	hc = malloc(sizeof(*hc), M_DARWIN_HID, M_WAITOK | M_ZERO);
	hc->type = type;
	*privp = hc;
	return (kIOReturnSuccess);
}

static void
darwin_hid_uc_close(void *priv)
{

	free(priv, M_DARWIN_HID);
}

static int
darwin_hid_scalars(struct iokit_call *c, uint32_t in, uint32_t out)
{

	if (c->scalar_in_cnt < in || c->scalar_out_cnt < out)
		return (kIOReturnBadArgument);
	c->scalar_out_cnt = out;
	c->struct_out_size = 0;
	c->ool_out_size = 0;
	return (kIOReturnSuccess);
}

static int
darwin_hid_uc_method(void *priv, struct iokit_call *c)
{
	struct darwin_hid_conn *hc = priv;
	static struct timeval lasterr;
	static int curerr;
	int kr;

	/* the param client has the server's methods 3-11, 5 and 6 its own */
	if (hc->type == kIOHIDParamConnectType &&
	    (c->selector < 3 || c->selector > 11))
		goto unknown;
	switch (c->selector) {
	case 0:		/* createShmem(version) */
		if ((kr = darwin_hid_scalars(c, 1, 0)) != 0)
			return (kr);
		mtx_lock(&darwin_hid_mtx);
		darwin_hid_shmem_init(false);
		darwin_hid_open = true;
		mtx_unlock(&darwin_hid_mtx);
		return (kIOReturnSuccess);
	case 1:		/* setEventsEnable(bool) */
	case 2:		/* setCursorEnable(bool) */
	case 11:	/* setContinuousCursorEnable(bool) */
	case 8:		/* extUnregisterVirtualDisplay(token) */
		return (darwin_hid_scalars(c, 1, 0));
	case 9:		/* extSetVirtualDisplayBounds(token, bounds) */
		return (darwin_hid_scalars(c, 5, 0));
	case 3:		/* extPostEvent(evioLLEvent, int) */
	case 4:		/* extSetMouseLocation(point...) */
		c->struct_out_size = 0;
		c->scalar_out_cnt = 0;
		c->ool_out_size = 0;
		return (kIOReturnSuccess);
	case 5:
		/* server: extGetButtonEventNum(button); param:
		   extGetStateForSelector(selector) */
		if ((kr = darwin_hid_scalars(c, 1, 1)) != 0)
			return (kr);
		c->scalar_out[0] = 0;
		return (kIOReturnSuccess);
	case 6:
		if (hc->type == kIOHIDParamConnectType)
			/* extSetStateForSelector(selector, state) */
			return (darwin_hid_scalars(c, 2, 0));
		/* extSetBounds(IOGBounds) */
		if (c->struct_in_size < 8)
			return (kIOReturnBadArgument);
		mtx_lock(&darwin_hid_mtx);
		memcpy(darwin_hid_kva + EVG_BASE + EVG_WORKBOUNDS,
		    c->struct_in, 8);
		mtx_unlock(&darwin_hid_mtx);
		c->struct_out_size = 0;
		c->scalar_out_cnt = 0;
		c->ool_out_size = 0;
		return (kIOReturnSuccess);
	case 7:		/* extRegisterVirtualDisplay() -> token */
		if ((kr = darwin_hid_scalars(c, 0, 1)) != 0)
			return (kr);
		mtx_lock(&darwin_hid_mtx);
		if (darwin_hid_screens >= EV_MAX_SCREENS) {
			mtx_unlock(&darwin_hid_mtx);
			return (kIOReturnBadArgument);
		}
		c->scalar_out[0] = SCREENTOKEN + darwin_hid_screens++;
		mtx_unlock(&darwin_hid_mtx);
		return (kIOReturnSuccess);
	case 10:	/* extGetUserHidActivityState() -> idle */
		if ((kr = darwin_hid_scalars(c, 0, 1)) != 0)
			return (kr);
		c->scalar_out[0] = 0;
		return (kIOReturnSuccess);
	case 12:	/* extSetOnScreenBounds(point, bounds) */
		if (c->struct_in_size < 12)
			return (kIOReturnBadArgument);
		mtx_lock(&darwin_hid_mtx);
		/* data: x, y, minx, miny, maxx, maxy; EvGlobals' order */
		*(volatile int16_t *)(darwin_hid_kva + EVG_BASE +
		    EVG_WORKBOUNDS) = ((const int16_t *)c->struct_in)[2];
		*(volatile int16_t *)(darwin_hid_kva + EVG_BASE +
		    EVG_WORKBOUNDS + 2) = ((const int16_t *)c->struct_in)[4];
		*(volatile int16_t *)(darwin_hid_kva + EVG_BASE +
		    EVG_WORKBOUNDS + 4) = ((const int16_t *)c->struct_in)[3];
		*(volatile int16_t *)(darwin_hid_kva + EVG_BASE +
		    EVG_WORKBOUNDS + 6) = ((const int16_t *)c->struct_in)[5];
		mtx_unlock(&darwin_hid_mtx);
		c->struct_out_size = 0;
		c->scalar_out_cnt = 0;
		c->ool_out_size = 0;
		return (kIOReturnSuccess);
	}
unknown:
	if (ppsratecheck(&lasterr, &curerr, 5))
		darwin_log("darwin: IOHIDSystem: pid %d: connect type %u method "
		    "%u not implemented\n", curproc->p_pid, hc->type,
		    c->selector);
	return (kIOReturnUnsupported);
}

static int
darwin_hid_uc_memory(void *priv __unused, uint32_t type, vm_object_t *objp,
    uint64_t *sizep, int *protp __unused)
{

	if (type != kIOHIDGlobalMemory)
		return (kIOReturnBadArgument);
	vm_object_reference(darwin_hid_obj);
	*objp = darwin_hid_obj;
	*sizep = SHMEM_SIZE;
	return (kIOReturnSuccess);
}

static const struct iokit_uc_ops darwin_hid_uc_ops = {
	.open = darwin_hid_uc_open,
	.close = darwin_hid_uc_close,
	.method = darwin_hid_uc_method,
	.memory = darwin_hid_uc_memory,
};

static void
hid_param(struct iokit_value *d, const char *key, uint64_t v, int bits)
{

	iokit_value_dict_set(d, key, iokit_value_number(v, bits));
}

/*
 * The HIDParameters property, as IOHIDSystem::createParameters makes it
 * (IOHIDFamily-2238; its clickSpaceThresh is never set, so 0, 0).
 * IOHIDGetParameter (NXClickTime and the like) reads its keys from here
 * through the param connection's service; only a key missing here and as
 * a property of its own sends it to the HID event system client instead.
 * That client's open goes to com.apple.iohideventsystem, which
 * WindowServer serves itself once its event system is open, and
 * SkyLight's server setup asks for NXClickTime before that: without these
 * WindowServer deadlocks on its own service.
 */
static struct iokit_value *
darwin_hid_params(void)
{
	struct iokit_value *d, *a;

	d = iokit_value_dict();
	iokit_value_dict_set(d, "HIDDefaultParameters", iokit_value_bool(true));
	hid_param(d, "HIDClickTime", 500000000, 64);	/* EV_DCLICKTIME */
	a = iokit_value_array();
	iokit_value_array_add(a, iokit_value_number(0, 32));
	iokit_value_array_add(a, iokit_value_number(0, 32));
	iokit_value_dict_set(d, "HIDClickSpace", a);
	hid_param(d, "HIDKeyRepeat", 83333333, 64);	/* EV_DEFAULTKEYREPEAT */
	hid_param(d, "HIDInitialKeyRepeat", 500000000, 64);
	/* EV_DEFAULTPOINTERACCELLEVEL, IOFixed */
	hid_param(d, "HIDPointerAcceleration", 0xb000, 32);
	hid_param(d, "HIDMouseAcceleration", 0xb000, 32);
	hid_param(d, "HIDTrackpadAcceleration", 0xb000, 32);
	/* EV_DEFAULTSCROLLACCELLEVEL */
	hid_param(d, "HIDScrollAcceleration", 0x5000, 32);
	hid_param(d, "HIDMouseScrollAcceleration", 0x5000, 32);
	hid_param(d, "HIDTrackpadScrollAcceleration", 0x5000, 32);
	/* kIOHIDButtonMode_EnableRightClick */
	hid_param(d, "HIDPointerButtonMode", 2, 32);
	hid_param(d, "HIDF12EjectDelay", 250, 32);	/* kEjectF12DelayMS */
	hid_param(d, "EjectDelay", 0, 32);		/* kEjectKeyDelayMS */
	hid_param(d, "HIDSlowKeysDelay", 0, 32);
	hid_param(d, "HIDStickyKeysDisabled", 0, 32);
	hid_param(d, "HIDStickyKeysOn", 0, 32);
	hid_param(d, "HIDStickyKeysShiftToggles", 0, 32);
	hid_param(d, "HIDMouseKeysOptionToggles", 0, 32);
	hid_param(d, "HIDFKeyMode", 0, 32);
	return (d);
}

/* IOHIDSystem under res (IOResources), with its shared memory. */
void
darwin_hid_init(struct iokit_object *res)
{
	struct iokit_object *hid;
	vm_page_t *ma;
	u_int i, n;

	darwin_hid_size = round_page(SHMEM_SIZE);
	n = atop(darwin_hid_size);
	darwin_hid_obj = vm_pager_allocate(OBJT_PHYS, 0, darwin_hid_size,
	    VM_PROT_DEFAULT, 0, NULL);
	ma = malloc(n * sizeof(*ma), M_DARWIN_HID, M_WAITOK);
	VM_OBJECT_WLOCK(darwin_hid_obj);
	for (i = 0; i < n; i++)
		ma[i] = vm_page_grab(darwin_hid_obj, i, VM_ALLOC_ZERO);
	VM_OBJECT_WUNLOCK(darwin_hid_obj);
	for (i = 0; i < n; i++) {
		vm_page_valid(ma[i]);
		vm_page_xunbusy(ma[i]);
	}
	darwin_hid_kva = (char *)kva_alloc(darwin_hid_size);
	pmap_qenter((vm_offset_t)darwin_hid_kva, ma, n);
	free(ma, M_DARWIN_HID);
	mtx_lock(&darwin_hid_mtx);
	darwin_hid_shmem_init(true);
	darwin_hid_open = false;
	darwin_hid_screens = 0;
	mtx_unlock(&darwin_hid_mtx);

	hid = iokit_entry_create(ENTRY_CLASSES("IOHIDSystem"), "IOHIDSystem");
	iokit_entry_set_property(hid, "HIDParameters", darwin_hid_params());
	iokit_entry_set_userclient(hid, "IOHIDUserClient", &darwin_hid_uc_ops,
	    NULL);
	iokit_entry_attach(hid, res, IOKIT_PLANE_SERVICE);
}

/* After iokit_registry_reset has closed the connections. */
void
darwin_hid_fini(void)
{

	if (darwin_hid_kva != NULL) {
		pmap_qremove((vm_offset_t)darwin_hid_kva,
		    atop(darwin_hid_size));
		kva_free((vm_offset_t)darwin_hid_kva, darwin_hid_size);
		darwin_hid_kva = NULL;
	}
	if (darwin_hid_obj != NULL) {
		vm_object_deallocate(darwin_hid_obj);
		darwin_hid_obj = NULL;
	}
}
