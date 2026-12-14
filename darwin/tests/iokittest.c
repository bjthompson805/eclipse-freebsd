/*
 * iokittest: mach.ko's IOKit (compat/mach/iokit.c) through its MIG
 * interface, the way Apple's IOKit.framework reaches it: the main port
 * (host_get_io_master, mach_host 205), the server version, the registry
 * root, entries by path in the IOService and IOPower planes, names, paths,
 * classes, properties in libkern's binary serialization and as raw bytes,
 * matching (by class, by property, all services) with the _bin routines,
 * child and recursive registry iterators and reset, a user client
 * (IOServiceOpen of IOPMrootDomain) and an interest notification, a
 * request on a port that isn't the main port, and the network entries
 * (IONetworkStack; an IOEthernetInterface under its controller for each of
 * getifaddrs' Ethernet interfaces, with its BSD name, unit and the
 * controller's MAC address).  The registry is darwin.ko's
 * (darwin_iokit.c).  Darling's own IOKit.framework talks to its iokitd,
 * so this uses client stubs generated from xnu's device.defs (iokit_user.c).
 * Build: semtest.sh iokittest.
 */
#define	IOKIT	1		/* device_types.h's io_* types */
#include <sys/socket.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <net/if_types.h>
#include <ifaddrs.h>
#include <mach/mach.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "iokit_user.c"		/* migcom's client stubs (device.defs) */

extern kern_return_t host_get_io_master(host_t, mach_port_t *);

#define	kIOReturnNotFound	0xe00002f0
#define	kIOReturnNotPrivileged	0xe00002c1
#define	kIOReturnUnsupported	0xe00002c7
#define	kIOReturnNoDevice	0xe00002c0

static int passed, failed;

static void
expect(int ok, const char *what)
{
	printf("%s: %s\n", ok ? "ok" : "FAIL", what);
	if (ok)
		passed++;
	else
		failed++;
}

/* A one-pair matching dictionary in libkern's binary serialization. */
static mach_msg_type_number_t
match1(char *buf, const char *key, const char *str, const void *data,
    uint32_t dlen)
{
	uint32_t *w = (uint32_t *)buf, n = 0, len;

	w[n++] = 0x000000d3;			/* signature */
	w[n++] = 0x80000000 | 0x01000000 | 1;	/* dictionary, 1 pair, end */
	len = strlen(key) + 1;
	w[n++] = 0x08000000 | len;		/* symbol */
	memset(&w[n], 0, (len + 3) & ~3);
	memcpy(&w[n], key, len);
	n += (len + 3) / 4;
	if (str != NULL) {
		len = strlen(str);
		w[n++] = 0x80000000 | 0x09000000 | len;	/* string, end */
		memset(&w[n], 0, (len + 3) & ~3);
		memcpy(&w[n], str, len);
		n += (len + 3) / 4;
	} else {
		/* a dictionary value: { "model" = data } */
		w[n++] = 0x80000000 | 0x01000000 | 1;
		len = sizeof("model");
		w[n++] = 0x08000000 | len;
		memset(&w[n], 0, (len + 3) & ~3);
		memcpy(&w[n], "model", len);
		n += (len + 3) / 4;
		w[n++] = 0x80000000 | 0x0a000000 | dlen;	/* data, end */
		memset(&w[n], 0, (dlen + 3) & ~3);
		memcpy(&w[n], data, dlen);
		n += (dlen + 3) / 4;
	}
	return (n * 4);
}

static int
count(io_object_t it)
{
	io_object_t o;
	int n = 0;

	while (io_iterator_next(it, &o) == KERN_SUCCESS && o != MACH_PORT_NULL) {
		n++;
		mach_port_deallocate(mach_task_self(), o);
	}
	return (n);
}

static uint64_t
entry_id(io_object_t o)
{
	uint64_t id = 0;

	io_registry_entry_get_registry_entry_id(o, &id);
	return (id);
}

/* The Ethernet interfaces getifaddrs lists; the first one's name and MAC. */
static int
ether_interfaces(char *first, size_t len, unsigned char mac[6])
{
	struct ifaddrs *ifa, *list;
	struct sockaddr_dl *sdl;
	int n = 0;

	if (getifaddrs(&list) != 0)
		return (-1);
	for (ifa = list; ifa != NULL; ifa = ifa->ifa_next) {
		if (ifa->ifa_addr == NULL || ifa->ifa_addr->sa_family != AF_LINK)
			continue;
		sdl = (struct sockaddr_dl *)ifa->ifa_addr;
		if (sdl->sdl_type != IFT_ETHER || sdl->sdl_alen != 6)
			continue;
		if (n++ == 0) {
			strlcpy(first, ifa->ifa_name, len);
			memcpy(mac, LLADDR(sdl), 6);
		}
	}
	freeifaddrs(list);
	return (n);
}

static int
memmem_ok(const char *h, size_t hl, const char *n, size_t nl)
{
	size_t i;

	for (i = 0; i + nl <= hl; i++)
		if (memcmp(h + i, n, nl) == 0)
			return (1);
	return (0);
}

int
main(void)
{
	mach_port_t main_port = MACH_PORT_NULL, wake;
	io_object_t root, pe, pm, res, o, it, note;
	mach_port_t conn;		/* io_connect_t */
	io_name_t name;
	io_string_t path;
	io_struct_inband_t m, bytes;
	char props[4096];
	mach_vm_size_t size;
	io_buf_ptr_t ool;
	mach_msg_type_number_t cnt;
	kern_return_t kr, result;
	boolean_t b;
	uint64_t v;
	NDR_record_t ndr = NDR_record;
	int nether, nservices;
	char ifname[IFNAMSIZ];
	unsigned char mac[6];

	setvbuf(stdout, NULL, _IONBF, 0);
	kr = host_get_io_master(mach_host_self(), &main_port);
	expect(kr == KERN_SUCCESS && MACH_PORT_VALID(main_port),
	    "host_get_io_master gives the main port");
	expect(io_server_version(main_port, &v) == KERN_SUCCESS &&
	    v >= 20140421, "io_server_version (binary serialization)");

	expect(io_registry_get_root_entry(main_port, &root) == KERN_SUCCESS &&
	    io_object_get_class(root, name) == KERN_SUCCESS &&
	    strcmp(name, "IORegistryEntry") == 0 &&
	    io_registry_entry_get_name(root, name) == KERN_SUCCESS &&
	    strcmp(name, "Root") == 0, "the root: IORegistryEntry \"Root\"");

	expect(io_registry_entry_from_path(main_port, "IOService:/J815AP",
	    &pe) == KERN_SUCCESS && io_object_get_class(pe, name) ==
	    KERN_SUCCESS && strcmp(name, "IOPlatformExpertDevice") == 0,
	    "IOService:/J815AP is the platform expert");
	expect(io_object_conforms_to(pe, "IOService", &b) == KERN_SUCCESS &&
	    b && io_object_conforms_to(pe, "IOResources", &b) ==
	    KERN_SUCCESS && !b, "its class conforms to IOService only");
	expect(io_registry_entry_get_name_in_plane(pe, "IODeviceTree", name) ==
	    KERN_SUCCESS && strcmp(name, "device-tree") == 0,
	    "its name in IODeviceTree is device-tree");

	expect(io_registry_entry_from_path(main_port,
	    "IOPower:/IOPowerConnection/IOPMrootDomain", &pm) == KERN_SUCCESS &&
	    io_registry_entry_get_path(pm, "IOService", path) == KERN_SUCCESS &&
	    strcmp(path, "IOService:/J815AP/IOPMrootDomain") == 0,
	    "IORegisterForSystemPower's path, and IOPMrootDomain's in IOService");
	expect(io_registry_entry_from_path(main_port, "IOService:/NoSuch",
	    &o) == kIOReturnNotFound, "a path to nothing: kIOReturnNotFound");

	size = sizeof(props);
	ool = NULL;
	cnt = 0;
	kr = io_registry_entry_get_properties_bin_buf(pe,
	    (mach_vm_address_t)props, &size, &ool, &cnt);
	expect(kr == KERN_SUCCESS && size > 4 && ool == NULL &&
	    *(uint32_t *)props == 0xd3 &&
	    memmem_ok(props, size, "IOPlatformUUID", 14) &&
	    memmem_ok(props, size, "Mac17,4", 7),
	    "properties, binary, in the caller's buffer");
	size = 8;
	kr = io_registry_entry_get_properties_bin_buf(pe,
	    (mach_vm_address_t)props, &size, &ool, &cnt);
	expect(kr == KERN_SUCCESS && size == 0 && ool != NULL && cnt > 8 &&
	    *(uint32_t *)ool == 0xd3,
	    "properties, out of line when the buffer is too small");
	if (ool != NULL)
		vm_deallocate(mach_task_self(), (vm_address_t)ool, cnt);
	cnt = sizeof(bytes);
	expect(io_registry_entry_get_property_bytes(pe, "model", bytes,
	    &cnt) == KERN_SUCCESS && cnt == 8 &&
	    memcmp(bytes, "Mac17,4", 8) == 0, "a property's bytes (model)");

	cnt = match1(m, "IOProviderClass", "IOPMrootDomain", NULL, 0);
	expect(io_service_get_matching_service_bin(main_port, m, cnt, &o) ==
	    KERN_SUCCESS && entry_id(o) == entry_id(pm),
	    "matching IOProviderClass IOPMrootDomain");
	cnt = match1(m, "IOPropertyMatch", NULL, "Mac17,4", 8);
	expect(io_service_get_matching_service_bin(main_port, m, cnt, &o) ==
	    KERN_SUCCESS && entry_id(o) == entry_id(pe),
	    "matching IOPropertyMatch model");
	cnt = match1(m, "IOProviderClass", "IONoSuchClass", NULL, 0);
	expect(io_service_get_matching_service_bin(main_port, m, cnt, &o) ==
	    kIOReturnNotFound, "no match: kIOReturnNotFound");
	/*
	 * The platform expert, IOResources, IONetworkStack, IOPMrootDomain,
	 * and a controller and interface for each Ethernet interface.
	 */
	nether = ether_interfaces(ifname, sizeof(ifname), mac);
	nservices = 4 + 2 * nether;
	printf("  %d Ethernet interfaces, %d services\n", nether, nservices);
	cnt = match1(m, "IOProviderClass", "IOService", NULL, 0);
	expect(io_service_get_matching_services_bin(main_port, m, cnt, &it) ==
	    KERN_SUCCESS && count(it) == nservices, "every service");
	expect(io_iterator_reset(it) == KERN_SUCCESS &&
	    count(it) == nservices, "and the same again after a reset");

	expect(io_registry_entry_get_child_iterator(root, "IOService", &it) ==
	    KERN_SUCCESS && count(it) == 2, "the root's IOService children: 2");
	expect(io_registry_entry_create_iterator(root, "IOService", 1, &it) ==
	    KERN_SUCCESS && count(it) == nservices,
	    "a recursive iterator: every service");

	cnt = match1(m, "IOProviderClass", "IONetworkInterface", NULL, 0);
	expect(io_service_get_matching_services_bin(main_port, m, cnt, &it) ==
	    KERN_SUCCESS && count(it) == nether,
	    "an IONetworkInterface per Ethernet interface");
	cnt = match1(m, "IOProviderClass", "IONetworkStack", NULL, 0);
	expect(io_service_get_matching_service_bin(main_port, m, cnt, &o) ==
	    KERN_SUCCESS && io_registry_entry_get_path(o, "IOService", path) ==
	    KERN_SUCCESS && strcmp(path, "IOService:/IOResources/IONetworkStack")
	    == 0 && io_service_open_extended(o, mach_task_self(), 0, ndr,
	    NULL, 0, &result, &conn) == KERN_SUCCESS && result == KERN_SUCCESS &&
	    io_service_close(conn) == KERN_SUCCESS,
	    "IONetworkStack under IOResources, and IOServiceOpen of it");
	if (nether > 0) {
		io_object_t ctl;
		uint32_t unit = ~0u;
		size_t i;

		/* a key matching doesn't know compares the property */
		cnt = match1(m, "BSD Name", ifname, NULL, 0);
		expect(io_service_get_matching_service_bin(main_port, m, cnt,
		    &o) == KERN_SUCCESS && io_object_get_class(o, name) ==
		    KERN_SUCCESS && strcmp(name, "IOEthernetInterface") == 0 &&
		    io_registry_entry_get_name(o, name) == KERN_SUCCESS &&
		    strcmp(name, ifname) == 0,
		    "the first one's IOEthernetInterface, by BSD Name");
		/* the name's trailing digits ("n1w0": 0) */
		for (i = strlen(ifname); i > 0 && ifname[i - 1] >= '0' &&
		    ifname[i - 1] <= '9'; i--)
			;
		cnt = sizeof(unit);
		expect(io_registry_entry_get_property_bytes(o,
		    "IOInterfaceUnit", (char *)&unit, &cnt) == KERN_SUCCESS &&
		    cnt == 4 && unit == strtoul(ifname + i, NULL, 10),
		    "its IOInterfaceUnit");
		cnt = sizeof(bytes);
		/* IORegistryEntryGetParentEntry */
		expect(io_registry_entry_get_parent_iterator(o, "IOService",
		    &it) == KERN_SUCCESS && io_iterator_next(it, &ctl) ==
		    KERN_SUCCESS && io_object_conforms_to(ctl,
		    "IONetworkController", &b) == KERN_SUCCESS && b &&
		    io_registry_entry_get_property_bytes(ctl, "IOMACAddress",
		    bytes, &cnt) == KERN_SUCCESS && cnt == 6 &&
		    memcmp(bytes, mac, 6) == 0,
		    "its controller, with the interface's MAC address");
	}
	expect(io_registry_entry_get_parent_iterator(pm, "IOPower", &it) ==
	    KERN_SUCCESS && io_iterator_next(it, &o) == KERN_SUCCESS &&
	    io_registry_entry_get_name(o, name) == KERN_SUCCESS &&
	    strcmp(name, "IOPowerConnection") == 0,
	    "IOPMrootDomain's parent in IOPower: IOPowerConnection");

	kr = io_service_open_extended(pm, mach_task_self(), 0, ndr, NULL, 0,
	    &result, &conn);
	/* a connection is no io_object_t (IKOT_IOKIT_CONNECT), as on xnu */
	expect(kr == KERN_SUCCESS && result == KERN_SUCCESS &&
	    MACH_PORT_VALID(conn) && io_object_get_class(conn, name) != 0,
	    "IOServiceOpen of IOPMrootDomain: a connection");
	expect(io_connect_get_service(conn, &o) == KERN_SUCCESS &&
	    entry_id(o) == entry_id(pm) && io_service_close(conn) ==
	    KERN_SUCCESS, "its service, and close");
	expect(io_registry_entry_from_path(main_port, "IOService:/IOResources",
	    &res) == KERN_SUCCESS && io_service_open_extended(res,
	    mach_task_self(), 0, ndr, NULL, 0, &result, &conn) ==
	    KERN_SUCCESS && result == kIOReturnUnsupported,
	    "IOServiceOpen without a user client class: unsupported");

	mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &wake);
	{
		io_async_ref64_t ref = { 0 };

		/* the _64 routine; a 64-bit client's stub has no suffix */
		kr = io_service_add_interest_notification(pm,
		    "IOAppPowerStateInterest", wake, ref, 8, &note);
	}
	expect(kr == KERN_SUCCESS && MACH_PORT_VALID(note),
	    "an interest notification on IOPMrootDomain");

	expect(io_registry_entry_from_path(mach_task_self(),
	    "IOService:/J815AP", &o) == kIOReturnNotPrivileged,
	    "the task port as the main port: kIOReturnNotPrivileged");

	printf("iokittest: %d/%d passed\n", passed, passed + failed);
	return (failed != 0);
}
