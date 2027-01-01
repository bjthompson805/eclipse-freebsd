/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * The input devices: a pointer and a keyboard, as IOHIDFamily's
 * IOHIDEventService (an IOHIDEventDriver on a Mac), whose events the HID
 * event system in WindowServer reads.  The events come from the host's
 * window (darwin-display-host, through darwin_pvgpu.c's host connection): an
 * absolute pointer in the display's 0..1 range, buttons, scrolling and
 * keys as HID usages.
 *
 * The event system matches IOHIDEventService services (HIDServiceSupport)
 * and opens each with IOServiceOpen type 'esuc' (IOHIDEventService-
 * UserClient.cpp, IOHIDFamily-2238): method 0 open(options), 1 close,
 * 2 copyEvent, 3 setElementValue(usage page, usage, value), 4
 * copyMatchingEvent; IOConnectMapMemory of the event queue (any type, an
 * IOSharedDataQueue of kQueueSizeMax bytes) and IOConnectSetNotification-
 * Port, to which a header-only message goes when the queue turns
 * non-empty.  Each connection has its own queue, as each user client has
 * in xnu; events go to the open ones.
 *
 * An event in the queue is what IOHIDEvent::readBytes writes, and what
 * IOKit's IOHIDEventCreateData makes (checked in the Apple root, scratch
 * probe hidprobe.c): IOHIDSystemQueueElement {u64 time stamp
 * (mach_absolute_time), u64 sender ID, u32 options, u32 attribute length,
 * u32 event count}, then each event's IOHIDEventData {u32 size, u32 type,
 * u32 options, u8 depth, 3 reserved} and its fields, children after their
 * parent with depth 1.  Positions are IOFixed (16.16).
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
#define	kIOReturnNoMemory	0xe00002bd
#define	kIOReturnBadArgument	0xe00002c2
#define	kIOReturnUnsupported	0xe00002c7
#define	kIOReturnStillOpen	0xe00002d0

#define	kIOHIDEventServiceUserClientType	0x65737563	/* 'esuc' */
#define	ESUC_OPEN		0
#define	ESUC_CLOSE		1
#define	ESUC_COPY_EVENT		2
#define	ESUC_SET_ELEMENT_VALUE	3
#define	ESUC_COPY_MATCHING_EVENT 4

#define	QUEUE_SIZE		16384	/* kQueueSizeMax */
#define	DQ_HEADER		12	/* queueSize, head, tail */
#define	DQ_APPENDIX		(4 + 24)	/* version, mach_msg_header_t */
#define	DQ_MEMORY		(DQ_HEADER + QUEUE_SIZE + DQ_APPENDIX)

/* IOHIDEventTypes.h */
#define	kIOHIDEventTypeButton	2
#define	kIOHIDEventTypeKeyboard	3
#define	kIOHIDEventTypeScroll	6
#define	kIOHIDEventTypePointer	17
#define	kIOHIDEventOptionIsAbsolute	0x1

#define	QE_SIZE			28	/* IOHIDSystemQueueElement */
#define	EV_HEADER		16	/* IOHIDEventData */
/*
 * A pointer event in a service's queue is the kernel's IOHIDPointerEvent-
 * Data: x, y, z as doubles (IOHIDEvent::absolutePointerEvent's
 * CAST_FIXED_TO_DOUBLE), the button mask, 4 bytes of padding: 48 bytes,
 * the minimum the event system's reader takes ("eventDataSize: 32 <
 * minimum size: 48 for type: 17").  (IOHIDEventCreateData, user space,
 * writes the older IOFixed form of size 32; the reader of a queue does
 * not take that.)  Scrolling is still IOFixed (_axisEvent).
 */
#define	EV_POINTER		(EV_HEADER + 32)	/* x, y, z, button mask */
#define	EV_BUTTON		(EV_HEADER + 16)
#define	EV_KEYBOARD		(EV_HEADER + 16)
#define	EV_SCROLL		(EV_HEADER + 12)	/* x, y, z */
#define	EV_BUTTONS		3	/* left, right, middle */
#define	EV_MAX			(QE_SIZE + EV_POINTER + \
				    EV_BUTTONS * (QE_SIZE + EV_BUTTON))

static MALLOC_DEFINE(M_DARWIN_HIDEV, "darwin_hidevent", "Darwin HID events");

struct hidev_conn;

struct hidev_svc {
	const char	*name;
	uint32_t	page;		/* its primary usage */
	uint32_t	usage;
	LIST_HEAD(, hidev_conn) conns;
};

struct hidev_conn {
	struct hidev_svc *svc;
	LIST_ENTRY(hidev_conn) link;
	bool		open;		/* method 0 */
	vm_object_t	obj;
	char		*kva;
	vm_size_t	size;
	void		*port;		/* the notification port, or NULL */
};

static struct hidev_svc hidev_pointer = {
	.name = "Apple display pointer",
	.page = 1,			/* generic desktop */
	.usage = 2,			/* mouse */
};
static struct hidev_svc hidev_keyboard = {
	.name = "Apple display keyboard",
	.page = 1,
	.usage = 6,			/* keyboard */
};

/* the connections and their queues; the pointer's last buttons */
static struct sx hidev_sx;
static uint32_t hidev_buttons;

static int
hidev_open(void *arg, uint32_t type, struct proc *p __unused, void **privp)
{
	struct hidev_svc *svc = arg;
	struct hidev_conn *hc;
	vm_page_t *ma;
	u_int i, n;

	if (type != kIOHIDEventServiceUserClientType)
		return (kIOReturnUnsupported);
	hc = malloc(sizeof(*hc), M_DARWIN_HIDEV, M_WAITOK | M_ZERO);
	hc->svc = svc;
	hc->size = round_page(DQ_MEMORY);
	n = atop(hc->size);
	hc->obj = vm_pager_allocate(OBJT_PHYS, 0, hc->size, VM_PROT_DEFAULT,
	    0, NULL);
	ma = malloc(n * sizeof(*ma), M_DARWIN_HIDEV, M_WAITOK);
	VM_OBJECT_WLOCK(hc->obj);
	for (i = 0; i < n; i++)
		ma[i] = vm_page_grab(hc->obj, i, VM_ALLOC_ZERO);
	VM_OBJECT_WUNLOCK(hc->obj);
	for (i = 0; i < n; i++) {
		vm_page_valid(ma[i]);
		vm_page_xunbusy(ma[i]);
	}
	hc->kva = (char *)kva_alloc(hc->size);
	pmap_qenter((vm_offset_t)hc->kva, ma, n);
	free(ma, M_DARWIN_HIDEV);
	*(uint32_t *)hc->kva = QUEUE_SIZE;	/* head, tail, appendix 0 */

	sx_xlock(&hidev_sx);
	LIST_INSERT_HEAD(&svc->conns, hc, link);
	sx_xunlock(&hidev_sx);
	*privp = hc;
	return (kIOReturnSuccess);
}

static void
hidev_close(void *priv)
{
	struct hidev_conn *hc = priv;

	sx_xlock(&hidev_sx);
	LIST_REMOVE(hc, link);
	sx_xunlock(&hidev_sx);
	iokit_port_release(hc->port);
	pmap_qremove((vm_offset_t)hc->kva, atop(hc->size));
	kva_free((vm_offset_t)hc->kva, hc->size);
	vm_object_deallocate(hc->obj);	/* the client's mappings keep theirs */
	free(hc, M_DARWIN_HIDEV);
}

static int
hidev_method(void *priv, struct iokit_call *c)
{
	struct hidev_conn *hc = priv;
	int kr;

	c->scalar_out_cnt = 0;
	c->struct_out_size = 0;
	c->ool_out_size = 0;
	switch (c->selector) {
	case ESUC_OPEN:
		if (c->scalar_in_cnt < 1)
			return (kIOReturnBadArgument);
		sx_xlock(&hidev_sx);
		kr = hc->open ? kIOReturnStillOpen : kIOReturnSuccess;
		hc->open = true;
		sx_xunlock(&hidev_sx);
		darwin_log("darwin: %s: pid %d opened it (options 0x%jx)\n",
		    hc->svc->name, curproc->p_pid,
		    (uintmax_t)c->scalar_in[0]);
		return (kr);
	case ESUC_CLOSE:
		sx_xlock(&hidev_sx);
		hc->open = false;
		sx_xunlock(&hidev_sx);
		return (kIOReturnSuccess);
	case ESUC_SET_ELEMENT_VALUE:	/* the keyboard's LEDs: none here */
		return (c->scalar_in_cnt < 3 ? kIOReturnBadArgument :
		    kIOReturnSuccess);
	case ESUC_COPY_EVENT:		/* IOHIDEventService::copyEvent: none */
	case ESUC_COPY_MATCHING_EVENT:
		return (kIOReturnUnsupported);
	}
	return (kIOReturnBadArgument);	/* past kIOHIDEventServiceUserClient-
					   NumCommands */
}

static int
hidev_memory(void *priv, uint32_t type __unused, vm_object_t *objp,
    uint64_t *sizep, int *protp __unused)
{
	struct hidev_conn *hc = priv;

	vm_object_reference(hc->obj);
	*objp = hc->obj;
	*sizep = DQ_MEMORY;
	return (kIOReturnSuccess);
}

/* the queue may hold events already: IOHIDEventServiceQueue's port set */
static void
hidev_notify_port(void *priv, uint32_t type __unused, void *port,
    uint64_t reference __unused)
{
	struct hidev_conn *hc = priv;
	volatile uint32_t *hdr = (volatile uint32_t *)hc->kva;
	void *old;

	sx_xlock(&hidev_sx);
	old = hc->port;
	hc->port = port;
	if (port != NULL && hdr[1] != hdr[2])
		(void)iokit_port_notify(port, 0);
	sx_xunlock(&hidev_sx);
	iokit_port_release(old);
}

static const struct iokit_uc_ops hidev_ops = {
	.open = hidev_open,
	.close = hidev_close,
	.method = hidev_method,
	.memory = hidev_memory,
	.notify_port = hidev_notify_port,
};

/* An event's IOHIDEventData header at p. */
static void
ev_header(char *p, uint32_t size, uint32_t type, uint32_t options,
    uint8_t depth)
{

	memset(p, 0, size);
	*(uint32_t *)p = size;
	*(uint32_t *)(p + 4) = type;
	*(uint32_t *)(p + 8) = options;
	*(uint8_t *)(p + 12) = depth;
}

/*
 * The queue element's header, of count events.  Each child event in a
 * queue has one of its own in front too, unlike in IOHIDEventCreateData's
 * form: without it the event system's reader drops the child.
 */
static void
ev_element(char *p, uint32_t options, uint32_t count)
{
	uint64_t now;

	now = mach_abstime_now();
	memset(p, 0, QE_SIZE);
	*(uint64_t *)p = now;			/* mach_absolute_time */
	*(uint32_t *)(p + 16) = options;
	*(uint32_t *)(p + 24) = count;
}

/* IOFixed v as an IEEE 754 double's bits (no floating point in the kernel). */
static uint64_t
fixed_double(int32_t v)
{
	uint64_t m, sign;
	int msb;

	if (v == 0)
		return (0);
	sign = v < 0 ? 1ull << 63 : 0;
	m = v < 0 ? -(int64_t)v : v;
	msb = flsll(m) - 1;		/* the value is m * 2^-16 */
	return (sign | (uint64_t)(1023 + msb - 16) << 52 |
	    ((m << (52 - msb)) & ((1ull << 52) - 1)));
}

/* To each open connection of svc; hidev_sx held (one producer a queue). */
static void
hidev_post(struct hidev_svc *svc, const char *ev, uint32_t len)
{
	struct hidev_conn *hc;
	static struct timeval lasterr;
	static int curerr;
	bool wake;
	int error;

	sx_assert(&hidev_sx, SA_XLOCKED);
	LIST_FOREACH(hc, &svc->conns, link) {
		if (!hc->open)
			continue;
		wake = false;
		error = darwin_dataqueue_enqueue(hc->kva, DQ_MEMORY, ev, len,
		    &wake);
		if (wake && hc->port != NULL)
			(void)iokit_port_notify(hc->port, 0);
		if (error != 0 && ppsratecheck(&lasterr, &curerr, 1))
			darwin_log("darwin: %s: event dropped: %d\n",
			    svc->name, error);
	}
}

/*
 * The pointer at x, y (IOFixed, 0..1 across the display) with buttons
 * (bit 0 left, 1 right, 2 middle), as IOHIDEvent::absolutePointerEvent:
 * a button event child for each button that changed.  SkyLight takes the
 * press from the pointer event's mask, but counts clicks from the child;
 * with a click count of 0 no click brings a window to the front and no
 * title bar drags one.
 */
void
darwin_hidevent_pointer(int32_t x, int32_t y, uint32_t buttons)
{
	char ev[EV_MAX], *p;
	uint32_t changed, count, i;

	buttons &= (1u << EV_BUTTONS) - 1;
	sx_xlock(&hidev_sx);
	changed = buttons ^ hidev_buttons;
	hidev_buttons = buttons;

	p = ev + QE_SIZE;
	ev_header(p, EV_POINTER, kIOHIDEventTypePointer,
	    kIOHIDEventOptionIsAbsolute, 0);
	*(uint64_t *)(p + EV_HEADER) = fixed_double(x);
	*(uint64_t *)(p + EV_HEADER + 8) = fixed_double(y);
	*(uint32_t *)(p + EV_HEADER + 24) = buttons;
	p += EV_POINTER;
	count = 1;
	for (i = 0; i < EV_BUTTONS; i++) {
		if ((changed & (1u << i)) == 0)
			continue;
		ev_element(p, kIOHIDEventOptionIsAbsolute, 1);
		p += QE_SIZE;
		/* mask, pressure, number, click count, state */
		ev_header(p, EV_BUTTON, kIOHIDEventTypeButton,
		    kIOHIDEventOptionIsAbsolute, 1);
		*(uint32_t *)(p + EV_HEADER) = buttons;
		*(uint32_t *)(p + EV_HEADER + 4) =
		    (buttons & (1u << i)) != 0 ? 0x10000 : 0;
		*(uint8_t *)(p + EV_HEADER + 8) = i + 1;
		*(uint8_t *)(p + EV_HEADER + 9) = 1;
		*(uint32_t *)(p + EV_HEADER + 12) =
		    (buttons & (1u << i)) != 0;
		p += EV_BUTTON;
		count++;
	}
	ev_element(ev, kIOHIDEventOptionIsAbsolute, count);
	hidev_post(&hidev_pointer, ev, p - ev);
	sx_xunlock(&hidev_sx);
}

/* Scrolling by dx, dy (IOFixed; positive y is up, as a wheel's). */
void
darwin_hidevent_scroll(int32_t dx, int32_t dy)
{
	char ev[QE_SIZE + EV_SCROLL], *p = ev + QE_SIZE;

	ev_header(p, EV_SCROLL, kIOHIDEventTypeScroll, 0, 0);
	*(int32_t *)(p + EV_HEADER) = dx;
	*(int32_t *)(p + EV_HEADER + 4) = dy;
	ev_element(ev, 0, 1);
	sx_xlock(&hidev_sx);
	hidev_post(&hidev_pointer, ev, sizeof(ev));
	sx_xunlock(&hidev_sx);
}

/* A key (a HID usage: page 7 is the keyboard's) down or up. */
void
darwin_hidevent_key(uint32_t page, uint32_t usage, bool down)
{
	char ev[QE_SIZE + EV_KEYBOARD], *p = ev + QE_SIZE;

	/* usage page, usage (u16 each), down, flags, press count */
	ev_header(p, EV_KEYBOARD, kIOHIDEventTypeKeyboard,
	    kIOHIDEventOptionIsAbsolute, 0);
	*(uint16_t *)(p + EV_HEADER) = page;
	*(uint16_t *)(p + EV_HEADER + 2) = usage;
	*(uint32_t *)(p + EV_HEADER + 4) = down;
	*(uint8_t *)(p + EV_HEADER + 12) = 1;
	ev_element(ev, kIOHIDEventOptionIsAbsolute, 1);
	sx_xlock(&hidev_sx);
	hidev_post(&hidev_keyboard, ev, sizeof(ev));
	sx_xunlock(&hidev_sx);
}

static void
hidev_number(struct iokit_object *e, const char *key, uint64_t v)
{

	iokit_entry_set_property(e, key, iokit_value_number(v, 32));
}

static struct iokit_value *
hidev_usage_pair(uint32_t page, uint32_t usage)
{
	struct iokit_value *d;

	d = iokit_value_dict();
	iokit_value_dict_set(d, "DeviceUsagePage", iokit_value_number(page,
	    32));
	iokit_value_dict_set(d, "DeviceUsage", iokit_value_number(usage, 32));
	return (d);
}

/*
 * The properties a Mac's IOHIDEventDriver has, and the ones the
 * IOHIDEventServiceUserClient personality merges into each
 * IOHIDEventService (IOHIDFamily's Info.plist).
 */
static void
hidev_entry(struct iokit_object *res, struct hidev_svc *svc,
    uint32_t product)
{
	struct iokit_object *e;
	struct iokit_value *v;

	LIST_INIT(&svc->conns);
	e = iokit_entry_create(ENTRY_CLASSES("IOHIDEventDriver\0"
	    "IOHIDEventService"), "IOHIDEventDriver");
	iokit_entry_set_property(e, "IOClass",
	    iokit_value_string("IOHIDEventDriver"));
	iokit_entry_set_property(e, "IOProviderClass",
	    iokit_value_string("IOHIDInterface"));
	iokit_entry_set_property(e, "CFBundleIdentifier",
	    iokit_value_string("com.apple.iokit.IOHIDFamily"));
	iokit_entry_set_property(e, "Product", iokit_value_string(svc->name));
	iokit_entry_set_property(e, "Manufacturer",
	    iokit_value_string("Eclipse"));
	iokit_entry_set_property(e, "Transport",
	    iokit_value_string("Virtual"));
	hidev_number(e, "VendorID", 0x05ac);
	hidev_number(e, "ProductID", product);
	hidev_number(e, "LocationID", product);
	hidev_number(e, "CountryCode", 0);
	hidev_number(e, "ReportInterval", 8000);
	hidev_number(e, "PrimaryUsagePage", svc->page);
	hidev_number(e, "PrimaryUsage", svc->usage);
	v = iokit_value_array();
	iokit_value_array_add(v, hidev_usage_pair(svc->page, svc->usage));
	iokit_entry_set_property(e, "DeviceUsagePairs", v);
	iokit_entry_set_property(e, "Built-In", iokit_value_bool(false));
	if (svc == &hidev_pointer) {
		/* IOFixed: 400 dpi; a scroll wheel's 9 */
		hidev_number(e, "HIDPointerResolution", 400 << 16);
		hidev_number(e, "HIDScrollResolution", 9 << 16);
	}
	iokit_entry_set_property(e, "HIDServiceSupport",
	    iokit_value_bool(true));
	v = iokit_value_dict();
	iokit_value_dict_set(v, "7DDEECA8-A7B4-11DA-8A0E-0014519758EF",
	    iokit_value_string("IOHIDFamily.kext/Contents/PlugIns/"
	    "IOHIDLib.plugin"));
	iokit_value_dict_set(v, "FA12FA38-6F1A-11D4-BA0C-0005028F18D5",
	    iokit_value_string("IOHIDFamily.kext/Contents/PlugIns/"
	    "IOHIDLib.plugin"));
	iokit_entry_set_property(e, "IOCFPlugInTypes", v);
	iokit_entry_set_userclient(e, "IOHIDEventServiceUserClient",
	    &hidev_ops, svc);
	iokit_entry_attach(e, res, IOKIT_PLANE_SERVICE);
}

void
darwin_hidevent_init(struct iokit_object *res)
{

	sx_init(&hidev_sx, "darwin HID events");
	hidev_buttons = 0;
	hidev_entry(res, &hidev_pointer, 0x0101);
	hidev_entry(res, &hidev_keyboard, 0x0102);
}

/* After iokit_registry_reset has closed the connections. */
void
darwin_hidevent_fini(void)
{

	sx_destroy(&hidev_sx);
}
