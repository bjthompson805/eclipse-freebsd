/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * This Mac's I/O Registry, for mach.ko's IOKit (compat/mach/iokit.c): the
 * entries Apple's daemons look up before anything else, with the values
 * darwin.ko reports elsewhere (darwin_sysctl.c, darwin/identity/README.md).
 * Built when darwin.ko loads, dropped when it unloads.
 *
 *	Root
 *	  J815AP		IOPlatformExpertDevice (IOService plane;
 *	    IOPMrootDomain	   "device-tree" in IODeviceTree)
 *	      IORootParent
 *	    IOResources		IOResources
 *	      IONetworkStack	IONetworkStack
 *	      AppleDiagnosticDataAccessReadOnly (no syscfg data)
 *	      IOHIDSystem	IOHIDSystem (darwin_hid.c)
 *	      IOTimeSyncRootService (darwin_timesync.c)
 *	        IOTimeSyncDaemonService
 *	        IOTimeSyncClockManager
 *	      IOSurfaceRoot	IOSurfaceRoot (darwin_iosurface.c)
 *	      AppleSMCKeysEndpoint AppleSMC, no keys (darwin_smc.c)
 *	      IOWatchdog	never armed (darwin_watchdog.c)
 *	    chosen		this boot's ADT /chosen (IODeviceTree; darwin_adt.c)
 *	      manifest-properties
 *	    defaults		the ADT's /defaults (IODeviceTree)
 *	    arm-io		AppleARMIO (both planes; darwin_pvgpu.c)
 *	      gpu		  the paravirtual GPU and its display
 *	    n1w			IOEthernetController, one per interface
 *	      n1w0		  IOEthernetInterface
 *	  IORootParent		(IOPower plane)
 *	    IOPowerConnection
 *	      IOPMrootDomain
 *
 * As in xnu, a path's "/" is the root's first child in its plane, so
 * IOResources is IOService:/IOResources and arm-io IODeviceTree:/arm-io.
 *
 * The platform expert has the device tree root's model, compatible,
 * target-type and manufacturer (as data, as the ADT gives them), and
 * IOPlatformUUID, the Mac's own (darwin_adt.c; kern.hostuuid without the
 * ADT's chip IDs), upper case as macOS writes it, the main board's serial
 * number and others of the ADT root's, and the real serial number (the FDT
 * root's, which m1n1 takes from the ADT) as IOPlatformSerialNumber and
 * serial-number.  Under it in IODeviceTree, product: the ADT's /product
 * identity (product-description etc., for MobileGestalt).  IOPMrootDomain
 * has IOUserClientClass
 * RootDomainUserClient, so IORegisterForSystemPower's IOServiceOpen of it
 * works.  Its methods aren't implemented yet.
 *
 * Network interfaces: configd's InterfaceNamer waits for IONetworkStack
 * before it says the registry is quiet, and only then does
 * PreferencesMonitor make the network services; SCNetworkInterface knows
 * an interface by its IONetworkInterface entry and that entry's
 * controller (IOKit/network/IONetworkInterface.h, IONetworkController.h
 * keys).  Each of the host's Ethernet interfaces (IFT_ETHER, in the host's
 * vnet; the Apple jail shares it) gets a controller named for its FreeBSD
 * driver with its MAC address, and an interface below it with its own
 * name as the BSD name, the name split into prefix and unit (so
 * InterfaceNamer leaves it named), type, MTU and media lengths.  They are
 * Ethernet, not Wi-Fi (IO80211Controller), whatever the hardware is: Apple's
 * Wi-Fi stack (airportd, CoreWLAN) has nothing to talk to here.  A name
 * with no unit is marked IOSelfNamed instead.  Interfaces come and go
 * with FreeBSD's: added when ether_ifattach has set the address (or when
 * renamed or moved back into the host's vnet), removed on departure.  No
 * IOKit notification says so, so a daemon sees only the ones there when
 * it looks.  IONetworkStack has IOUserClientClass IONetworkStackUserClient
 * (IOServiceOpen of it works); its naming commands aren't implemented.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/endian.h>
#include <sys/eventhandler.h>
#include <sys/jail.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/queue.h>
#include <sys/socket.h>
#include <sys/sx.h>
#include <sys/ucred.h>

#include <net/ethernet.h>
#include <net/if.h>
#include <net/if_var.h>
#include <net/if_types.h>
#include <net/vnet.h>

#include <sys/mach/iokit.h>

#include <dev/ofw/openfirm.h>

#include <compat/darwin/darwin.h>

#define	ENTRY_CLASSES(c)	c "\0IOService\0IORegistryEntry\0"
#define	NETCTL_CLASSES		ENTRY_CLASSES("IOEthernetController\0" \
				    "IONetworkController")
#define	NETIF_CLASSES		ENTRY_CLASSES("IOEthernetInterface\0" \
				    "IONetworkInterface")

static MALLOC_DEFINE(M_DARWIN_IOKIT, "darwin_iokit", "Darwin I/O Registry");

/* One of the host's Ethernet interfaces in the registry. */
struct darwin_netif {
	LIST_ENTRY(darwin_netif) link;
	if_t		ifp;		/* compared, never followed */
	struct iokit_object *ctl;	/* the controller; the interface under it */
};

static struct sx darwin_netif_sx;
SX_SYSINIT(darwin_netif, &darwin_netif_sx, "darwin I/O Registry netifs");
static LIST_HEAD(, darwin_netif) darwin_netifs =
    LIST_HEAD_INITIALIZER(darwin_netifs);
static struct iokit_object *darwin_netif_parent;	/* the platform expert */
static eventhandler_tag darwin_netif_attach_tag, darwin_netif_arrival_tag,
    darwin_netif_departure_tag;

static void
prop_cdata(struct iokit_object *e, const char *key, const char *s, size_t len)
{

	iokit_entry_set_property(e, key, iokit_value_data(s, len));
}

/* NUL-terminated string data, as the device tree's string properties */
#define	PROP_CDATA(e, key, lit)	prop_cdata(e, key, lit, sizeof(lit))

/* A device tree number: 4 bytes of data, little endian. */
static void
prop_u32(struct iokit_object *e, const char *key, uint32_t v)
{
	uint8_t b[4];

	le32enc(b, v);
	iokit_entry_set_property(e, key, iokit_value_data(b, sizeof(b)));
}

/*
 * IODeviceTree:/product, from this Mac's static ADT (DeviceTree.j815ap.im4p
 * on macOS's Preboot, EmbeddedDeviceTrees-12661.41.1): the identity and
 * artwork properties MobileGestalt answers from (ProductTypeDescForAnalytics,
 * which apsd needs, is product-description). Hardware capability flags
 * (exclaves, virtualization, sandman, ...) are left out: they turn features
 * on; so are the artwork and graphics-featureset ones, which change how
 * CoreUI and WindowServer treat the (paravirtual) display.
 */
static void
darwin_iokit_product(struct iokit_object *pe)
{
	static const uint8_t product_id[20] = { 0x13, 0x94, 0x44, 0x27, 0x9c,
	    0x4c, 0x18, 0xbe, 0x40, 0xf8, 0x56, 0x68, 0xca, 0x8e, 0x1e, 0x95,
	    0x9e, 0x0c, 0xc2, 0x9f };
	struct iokit_object *p;

	p = iokit_entry_create("IOService\0IORegistryEntry\0", "product");
	PROP_CDATA(p, "name", "product");
	PROP_CDATA(p, "product-name", "MacBook Air (15-inch, M5)");
	PROP_CDATA(p, "product-description", "MacBook Air (15-inch, M5)");
	PROP_CDATA(p, "product-soc-name", "Apple M5");
	iokit_entry_set_property(p, "product-id",
	    iokit_value_data(product_id, sizeof(product_id)));
	PROP_CDATA(p, "fdr-product-type", "Mac17,4");
	PROP_CDATA(p, "sub-product-type", "Mac17,4");
	PROP_CDATA(p, "unique-model", "J815AP");
	PROP_CDATA(p, "compatible-device-fallback", "Mac16,13");
	PROP_CDATA(p, "compatible-app-variant", "MacFamily20,1");
	PROP_CDATA(p, "partition-style", "macOS");
	PROP_CDATA(p, "app-macho-architecture", "arm64");
	prop_u32(p, "udid-version", 2);
	iokit_entry_attach(p, pe, IOKIT_PLANE_DEVICETREE);
}

/*
 * IODeviceTree:/options, the NVRAM (IODTNVRAM), empty and in memory only:
 * root's IORegistryEntrySetCFProperty sets a variable until darwin.ko
 * unloads.  libIASUnifiedProgress keeps loginwindow's boot progress phases
 * there (IASSetCurrentInstallPhaseList); without it ("Unable to get
 * options") Installer Progress knew no phase, took loginwindow's first
 * "done" for the end and hid the Apple logo and its bar a second after
 * showing them.
 */
static void
darwin_iokit_nvram(struct iokit_object *pe)
{
	struct iokit_object *o;

	o = iokit_entry_create(ENTRY_CLASSES("IODTNVRAM"), "options");
	PROP_CDATA(o, "name", "options");
	iokit_entry_set_writable(o);
	iokit_entry_attach(o, pe, IOKIT_PLANE_DEVICETREE);
}

/*
 * The serial number iBoot put in the ADT root (syscfg SrNm), which m1n1
 * copies to the FDT root: IOPlatformSerialNumber and serial-number, as
 * macOS has them. None if the FDT has none.
 */
static void
darwin_iokit_serial(struct iokit_object *pe)
{
	char serial[33];
	ssize_t len;

	len = OF_getprop(OF_finddevice("/"), "serial-number", serial,
	    sizeof(serial) - 1);
	if (len <= 1)
		return;
	serial[len] = '\0';
	if (strlen(serial) == 0)
		return;
	iokit_entry_set_property(pe, "IOPlatformSerialNumber",
	    iokit_value_string(serial));
	prop_cdata(pe, "serial-number", serial, strlen(serial) + 1);
}

/*
 * A stub user client (darwin_iokit_stub_userclient): every open and every
 * call succeeds, outputs zeroed at the size the caller gave, and each
 * connect type and selector is logged the first time, with its counts.
 * For services a daemon only has to get past; what it really needs
 * shows up in the log.
 */
struct darwin_stub_conn {
	struct darwin_iokit_stub *stub;
	uint32_t	type;
};

/* darwin.h.  (A 64-bit mask with no bit for 256 logged AppleParavirt's
 * per-frame methods 256 and 258 on every call: the console flood.) */
bool
darwin_first_seen(darwin_seen_t seen, u_int n)
{
	static struct timeval last;
	static int count;

	if (n >= DARWIN_SEEN_MAX)
		return (ppsratecheck(&last, &count, 1));
	return (atomic_testandset_64(&seen[n / 64], n % 64) == 0);
}

/*
 * darwin.h: xnu's IOSharedDataQueue::enqueue on the queue memory at kva
 * (IODataQueueShared.h: u32 queue size, head, tail, then the entries,
 * each a u32 size and the data), size bytes of it mapped.  The client
 * moves head, darwin.ko tail.  *wakep: the client may be waiting, so the
 * queue's port gets a message.  Returns 0, EINVAL for a queue the client
 * broke, or ENOSPC.
 */
int
darwin_dataqueue_enqueue(char *kva, size_t size, const void *data,
    uint32_t len, bool *wakep)
{
	volatile uint32_t *hdr = (volatile uint32_t *)kva;
	char *q = kva + DARWIN_DQ_HEADER;
	uint32_t qsize, head, tail, esize, ntail;

	*wakep = false;
	qsize = hdr[0];
	head = atomic_load_acq_32(&hdr[1]);
	tail = hdr[2];
	if (len > UINT32_MAX - DARWIN_DQ_ENTRY_HEADER)
		return (EINVAL);
	esize = len + DARWIN_DQ_ENTRY_HEADER;
	if (qsize > size - DARWIN_DQ_HEADER || tail > qsize || head > qsize)
		return (EINVAL);
	if (tail >= head) {
		if (esize <= qsize - tail) {
			*(uint32_t *)(q + tail) = len;
			memcpy(q + tail + DARWIN_DQ_ENTRY_HEADER, data, len);
			ntail = tail + esize;
		} else if (head > esize) {
			/* wraps; the size at the end too, if it fits */
			*(uint32_t *)q = len;
			memcpy(q + DARWIN_DQ_ENTRY_HEADER, data, len);
			if (qsize - tail >= DARWIN_DQ_ENTRY_HEADER)
				*(uint32_t *)(q + tail) = len;
			ntail = esize;
		} else
			return (ENOSPC);
	} else {
		/* the tail never catches up with the head: '>' */
		if (head - tail > esize) {
			*(uint32_t *)(q + tail) = len;
			memcpy(q + tail + DARWIN_DQ_ENTRY_HEADER, data, len);
			ntail = tail + esize;
		} else
			return (ENOSPC);
	}
	atomic_store_rel_32(&hdr[2], ntail);
	/*
	 * The queue was empty, or the client emptied it while this was
	 * added and may be asleep: xnu re-reads the head after a full
	 * barrier and compares it with the tail it started from.
	 */
	if (tail != head) {
		atomic_thread_fence_seq_cst();
		head = atomic_load_32(&hdr[1]);
	}
	*wakep = head == tail;
	return (0);
}

static int
darwin_stub_open(void *arg, uint32_t type, struct proc *p, void **privp)
{
	struct darwin_iokit_stub *stub = arg;
	struct darwin_stub_conn *sc;

	if (darwin_first_seen(stub->types, type))
		darwin_log("darwin: %s: pid %d (%s) opens connect type %u\n",
		    stub->cls, p->p_pid, p->p_comm, type);
	sc = malloc(sizeof(*sc), M_DARWIN_IOKIT, M_WAITOK | M_ZERO);
	sc->stub = stub;
	sc->type = type;
	*privp = sc;
	return (0);
}

static void
darwin_stub_close(void *priv)
{

	free(priv, M_DARWIN_IOKIT);
}

static int
darwin_stub_method(void *priv, struct iokit_call *c)
{
	struct darwin_stub_conn *sc = priv;

	return (darwin_iokit_stub_method(sc->stub, sc->type, c));
}

/*
 * The stub's handling of one call, for user clients that implement some
 * methods and leave the rest to it: logged once, zeroed outputs, success.
 */
int
darwin_iokit_stub_method(struct darwin_iokit_stub *stub, uint32_t type,
    struct iokit_call *c)
{

	if (darwin_first_seen(stub->seen, c->selector))
		darwin_log("darwin: %s: pid %d (%s) type %u %smethod %u: "
		    "scalars %u in %u out, struct %u in %u out, ool %ju in %ju "
		    "out\n", stub->cls, curproc->p_pid, curproc->p_comm, type,
		    c->wake != NULL ? "async " : "", c->selector,
		    c->scalar_in_cnt, c->scalar_out_cnt, c->struct_in_size,
		    c->struct_out_size, (uintmax_t)c->ool_in_size,
		    (uintmax_t)c->ool_out_size);
	memset(c->scalar_out, 0, c->scalar_out_cnt * sizeof(uint64_t));
	memset(c->struct_out, 0, c->struct_out_size);
	c->ool_out_size = 0;
	return (0);
}

/*
 * A call for the log, each selector's first: counts, the scalars and the
 * first 96 bytes of the struct input.  For user clients still being read.
 */
void
darwin_iokit_log_call(const char *who, darwin_seen_t seen,
    const struct iokit_call *c)
{
	const uint8_t *p = c->struct_in;
	uint32_t i, n;

	if (!darwin_first_seen(seen, c->selector))
		return;
	darwin_log("darwin: %s: pid %d (%s) method %u: %u scalars in, %u bytes "
	    "in (%ju out of line), room for %u scalars, %u bytes (%ju out of "
	    "line)%s%s\n", who, curproc->p_pid, curproc->p_comm, c->selector,
	    c->scalar_in_cnt, c->struct_in_size, (uintmax_t)c->ool_in_size,
	    c->scalar_out_cnt, c->struct_out_size, (uintmax_t)c->ool_out_size,
	    c->wake != NULL ? ", async" : "",
	    c->var_out_ok ? ", an object out" : "");
	for (i = 0; i < c->scalar_in_cnt && i < 8; i++)
		darwin_log("darwin: %s: method %u scalar %u: 0x%jx\n", who,
		    c->selector, i, (uintmax_t)c->scalar_in[i]);
	n = MIN(c->struct_in_size, 96);
	for (i = 0; p != NULL && i < n; i += 16)
		darwin_log("darwin: %s: method %u in +0x%02x: %*D\n", who,
		    c->selector, i, (int)MIN(16, n - i), p + i, " ");
}

static const struct iokit_uc_ops darwin_stub_ops = {
	.open = darwin_stub_open,
	.close = darwin_stub_close,
	.method = darwin_stub_method,
};

void
darwin_iokit_stub_userclient(struct iokit_object *e,
    struct darwin_iokit_stub *stub)
{

	iokit_entry_set_userclient(e, stub->cls, &darwin_stub_ops, stub);
}

static bool
darwin_netif_wanted(if_t ifp)
{

	if (if_gettype(ifp) != IFT_ETHER || if_getaddrlen(ifp) != ETHER_ADDR_LEN)
		return (false);
#ifdef VIMAGE
	if (if_getvnet(ifp) != vnet0)
		return (false);
#endif
	return (true);
}

static struct darwin_netif *
darwin_netif_find(if_t ifp)
{
	struct darwin_netif *ni;

	sx_assert(&darwin_netif_sx, SA_XLOCKED);
	LIST_FOREACH(ni, &darwin_netifs, link)
		if (ni->ifp == ifp)
			return (ni);
	return (NULL);
}

/*
 * The controller and interface entries for ifp, as IONetworkController's
 * and IONetworkInterface's own properties (their kIO* keys).
 */
static void
darwin_netif_add(if_t ifp)
{
	struct iokit_object *ctl, *nif;
	struct darwin_netif *ni;
	const char *name;
	size_t plen;
	u_long unit;
	char prefix[IFNAMSIZ];

	if (!darwin_netif_wanted(ifp))
		return;
	sx_xlock(&darwin_netif_sx);
	if (darwin_netif_parent == NULL || darwin_netif_find(ifp) != NULL) {
		sx_xunlock(&darwin_netif_sx);
		return;
	}

	name = if_name(ifp);
	for (plen = strlen(name); plen > 0 &&
	    name[plen - 1] >= '0' && name[plen - 1] <= '9'; plen--)
		;
	strlcpy(prefix, name, MIN(plen + 1, sizeof(prefix)));
	unit = strtoul(name + plen, NULL, 10);

	ctl = iokit_entry_create(NETCTL_CLASSES, if_getdname(ifp));
	iokit_entry_set_property(ctl, "IOMACAddress",
	    iokit_value_data(if_getlladdr(ifp), ETHER_ADDR_LEN));
	iokit_entry_set_property(ctl, "IOFeatures", iokit_value_number(0, 32));
	if (plen == 0 || name[plen] == '\0')
		iokit_entry_set_property(ctl, "IOSelfNamed",
		    iokit_value_bool(true));

	nif = iokit_entry_create(NETIF_CLASSES, name);
	iokit_entry_set_property(nif, "BSD Name", iokit_value_string(name));
	iokit_entry_set_property(nif, "IOInterfaceType",
	    iokit_value_number(IFT_ETHER, 8));
	iokit_entry_set_property(nif, "IOMaxTransferUnit",
	    iokit_value_number(if_getmtu(ifp), 32));
	iokit_entry_set_property(nif, "IOMediaAddressLength",
	    iokit_value_number(ETHER_ADDR_LEN, 8));
	iokit_entry_set_property(nif, "IOMediaHeaderLength",
	    iokit_value_number(ETHER_HDR_LEN, 8));
	if (plen > 0 && name[plen] != '\0') {
		iokit_entry_set_property(nif, "IOInterfaceNamePrefix",
		    iokit_value_string(prefix));
		iokit_entry_set_property(nif, "IOInterfaceUnit",
		    iokit_value_number(unit, 32));
	}

	iokit_entry_attach(nif, ctl, IOKIT_PLANE_SERVICE);
	iokit_entry_attach(ctl, darwin_netif_parent, IOKIT_PLANE_SERVICE);

	ni = malloc(sizeof(*ni), M_DARWIN_IOKIT, M_WAITOK | M_ZERO);
	ni->ifp = ifp;
	ni->ctl = ctl;
	LIST_INSERT_HEAD(&darwin_netifs, ni, link);
	sx_xunlock(&darwin_netif_sx);
}

static void
darwin_netif_remove(if_t ifp)
{
	struct darwin_netif *ni;

	sx_xlock(&darwin_netif_sx);
	if ((ni = darwin_netif_find(ifp)) != NULL) {
		LIST_REMOVE(ni, link);
		iokit_entry_detach(ni->ctl);
		free(ni, M_DARWIN_IOKIT);
	}
	sx_xunlock(&darwin_netif_sx);
}

/* ether_ifattach_event: the address is set by now (ifnet_arrival isn't) */
static void
darwin_netif_attach_event(void *arg __unused, struct ifnet *ifp)
{

	darwin_netif_add(ifp);
}

/*
 * ifnet_arrival_event: a rename's second half, or a move back into the
 * host's vnet.  A new interface arrives with its address still zero and
 * is left to ether_ifattach_event.
 */
static void
darwin_netif_arrival_event(void *arg __unused, if_t ifp)
{
	static const uint8_t zero[ETHER_ADDR_LEN];

	if (darwin_netif_wanted(ifp) &&
	    memcmp(if_getlladdr(ifp), zero, sizeof(zero)) != 0)
		darwin_netif_add(ifp);
}

static void
darwin_netif_departure_event(void *arg __unused, if_t ifp)
{

	darwin_netif_remove(ifp);
}

static int
darwin_netif_add_cb(if_t ifp, void *arg __unused)
{

	darwin_netif_add(ifp);
	return (0);
}

static void
darwin_netif_init(struct iokit_object *pe)
{

	sx_xlock(&darwin_netif_sx);
	darwin_netif_parent = pe;
	sx_xunlock(&darwin_netif_sx);
	darwin_netif_attach_tag = EVENTHANDLER_REGISTER(ether_ifattach_event,
	    darwin_netif_attach_event, NULL, EVENTHANDLER_PRI_ANY);
	darwin_netif_arrival_tag = EVENTHANDLER_REGISTER(ifnet_arrival_event,
	    darwin_netif_arrival_event, NULL, EVENTHANDLER_PRI_ANY);
	darwin_netif_departure_tag = EVENTHANDLER_REGISTER(
	    ifnet_departure_event, darwin_netif_departure_event, NULL,
	    EVENTHANDLER_PRI_ANY);
	CURVNET_SET(vnet0);
	(void)if_foreach_sleep(NULL, NULL, darwin_netif_add_cb, NULL);
	CURVNET_RESTORE();
}

/* Before the registry goes: the entries go with it. */
static void
darwin_netif_fini(void)
{
	struct darwin_netif *ni;

	EVENTHANDLER_DEREGISTER(ether_ifattach_event, darwin_netif_attach_tag);
	EVENTHANDLER_DEREGISTER(ifnet_arrival_event, darwin_netif_arrival_tag);
	EVENTHANDLER_DEREGISTER(ifnet_departure_event,
	    darwin_netif_departure_tag);
	sx_xlock(&darwin_netif_sx);
	darwin_netif_parent = NULL;
	while ((ni = LIST_FIRST(&darwin_netifs)) != NULL) {
		LIST_REMOVE(ni, link);
		free(ni, M_DARWIN_IOKIT);
	}
	sx_xunlock(&darwin_netif_sx);
}

/*
 * iokit_user_client_trap (Mach trap 100): IOConnectTrap0-6's
 * (connect, index, p1..p6), on the connection's user client (mach.ko's
 * iokit_connect_trap).  Returns an IOReturn.
 */
int
darwin_iokit_trap(struct thread *td, void *argp)
{
	register_t *a = argp;
	uint64_t args[6];
	int i;

	for (i = 0; i < 6; i++)
		args[i] = a[2 + i];
	td->td_retval[0] = iokit_connect_trap((uint32_t)a[0], (uint32_t)a[1],
	    args);
	return (0);
}

void
darwin_iokit_init(void)
{
	struct iokit_object *root, *pe, *res, *stack, *adda, *patriarch, *conn;
	struct iokit_object *pm;
	char uuid[HOSTUUIDLEN];
	uint8_t u[16];
	int i;

	root = iokit_registry_root();

	pe = iokit_entry_create(ENTRY_CLASSES("IOPlatformExpertDevice"),
	    "J815AP");
	iokit_entry_set_plane_name(pe, IOKIT_PLANE_DEVICETREE, "device-tree");
	PROP_CDATA(pe, "model", "Mac17,4");
	PROP_CDATA(pe, "compatible", "J815AP\0Mac17,4\0AppleARM");
	PROP_CDATA(pe, "target-type", "J815");
	PROP_CDATA(pe, "manufacturer", "Apple Inc.");
	PROP_CDATA(pe, "name", "device-tree");
	if (darwin_platform_uuid(u))
		snprintf(uuid, sizeof(uuid), "%02x%02x%02x%02x-%02x%02x-"
		    "%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", u[0], u[1],
		    u[2], u[3], u[4], u[5], u[6], u[7], u[8], u[9], u[10],
		    u[11], u[12], u[13], u[14], u[15]);
	else
		getcredhostuuid(curthread->td_ucred, uuid, sizeof(uuid));
	for (i = 0; uuid[i] != '\0'; i++)
		if (uuid[i] >= 'a' && uuid[i] <= 'f')
			uuid[i] -= 'a' - 'A';
	iokit_entry_set_property(pe, "IOPlatformUUID",
	    iokit_value_string(uuid));
	darwin_iokit_serial(pe);
	iokit_entry_attach(pe, root, IOKIT_PLANE_SERVICE);
	iokit_entry_attach(pe, root, IOKIT_PLANE_DEVICETREE);
	darwin_iokit_product(pe);
	darwin_adt_init(pe);
	darwin_iokit_nvram(pe);

	/* xnu's setPlatform: under the platform expert device */
	res = iokit_entry_create(ENTRY_CLASSES("IOResources"), "IOResources");
	iokit_entry_set_property(res, "IOKit", iokit_value_string("IOService"));
	iokit_entry_set_property(res, "IOBSD", iokit_value_string("IOService"));
	iokit_entry_attach(res, pe, IOKIT_PLANE_SERVICE);

	stack = iokit_entry_create(ENTRY_CLASSES("IONetworkStack"),
	    "IONetworkStack");
	iokit_entry_set_property(stack, "IOUserClientClass",
	    iokit_value_string("IONetworkStackUserClient"));
	iokit_entry_attach(stack, res, IOKIT_PLANE_SERVICE);

	/*
	 * MobileGestalt's copySyscfgDictionary reads the syscfg blob from
	 * this service's AppleDiagnosticData; with no such service, and
	 * kern.hv_vmm_present 0, it waits 5 s for one to match.  Every
	 * process that asks (loginwindow, SecurityAgent: 10 s of the login)
	 * waited.  The service is here, without the data: MobileGestalt
	 * logs that it can't read it and goes on at once.
	 */
	adda = iokit_entry_create(
	    ENTRY_CLASSES("AppleDiagnosticDataAccessReadOnly"),
	    "AppleDiagnosticDataAccessReadOnly");
	iokit_entry_attach(adda, res, IOKIT_PLANE_SERVICE);
	darwin_hid_init(res);
	darwin_hidevent_init(res);
	darwin_timesync_init(res);
	darwin_bluetooth_init(res);
	darwin_iosurface_init(res);
	darwin_bootpolicy_init(res);
	darwin_keystore_init(res);
	darwin_credman_init(res);
	darwin_diskimage_init(res);
	darwin_lifs_init(res);
	darwin_apfs_init(res);
	darwin_smc_init(res);
	darwin_pvvideo_init(res);
	darwin_fairplay_init(res);
	darwin_watchdog_init(res);

	/*
	 * The power plane's top is IOPMrootDomain's patriarch, IORootParent
	 * (IOPMrootDomain::start), its power parent through a connection:
	 * IORegisterForSystemPower looks up
	 * IOPower:/IOPowerConnection/IOPMrootDomain.
	 */
	pm = iokit_entry_create(ENTRY_CLASSES("IOPMrootDomain"),
	    "IOPMrootDomain");
	iokit_entry_set_property(pm, "IOUserClientClass",
	    iokit_value_string("RootDomainUserClient"));
	iokit_entry_attach(pm, pe, IOKIT_PLANE_SERVICE);

	patriarch = iokit_entry_create(ENTRY_CLASSES("IORootParent"),
	    "IORootParent");
	iokit_entry_attach(patriarch, root, IOKIT_PLANE_POWER);
	iokit_entry_attach(patriarch, pm, IOKIT_PLANE_SERVICE);
	conn = iokit_entry_create(ENTRY_CLASSES("IOPowerConnection"),
	    "IOPowerConnection");
	iokit_entry_attach(conn, patriarch, IOKIT_PLANE_POWER);
	iokit_entry_attach(pm, conn, IOKIT_PLANE_POWER);

	darwin_pvgpu_init(pe);
	darwin_netif_init(pe);
}

void
darwin_iokit_fini(void)
{

	darwin_netif_fini();
	darwin_pvvideo_fini();
	darwin_fairplay_fini();
	iokit_registry_reset();
	darwin_hid_fini();
	darwin_hidevent_fini();
	darwin_bluetooth_fini();
	darwin_diskimage_fini();
	darwin_apfs_fini();
	darwin_pvgpu_fini();
	darwin_iosurface_fini();
}
