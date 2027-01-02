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
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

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

/* One method call with scalars only; *nout in: room, out: given. */
static kern_return_t
scalar_call(mach_port_t conn, uint32_t sel, uint64_t *in, uint32_t nin,
    uint64_t *out, uint32_t *nout)
{
	io_struct_inband_t sout;
	mach_msg_type_number_t soutcnt = 0, scnt = nout != NULL ? *nout : 0;
	mach_vm_size_t oolsize = 0;
	kern_return_t kr;
	uint64_t dummy[16];

	kr = io_connect_method(conn, sel, in, nin, NULL, 0, 0, 0, sout,
	    &soutcnt, out != NULL ? out : dummy, &scnt, 0, &oolsize);
	if (nout != NULL)
		*nout = scnt;
	return (kr);
}

/* IOConnectTrap: iokit_user_client_trap, Mach trap 100 */
static kern_return_t
connect_trap(mach_port_t conn, uint32_t index, uint64_t p1, uint64_t p2,
    uint64_t p3)
{
	register uint64_t x0 __asm__("x0") = conn;
	register uint64_t x1 __asm__("x1") = index;
	register uint64_t x2 __asm__("x2") = p1;
	register uint64_t x3 __asm__("x3") = p2;
	register uint64_t x4 __asm__("x4") = p3;
	register uint64_t x5 __asm__("x5") = 0;
	register uint64_t x6 __asm__("x6") = 0;
	register uint64_t x7 __asm__("x7") = 0;
	register int64_t x16 __asm__("x16") = -100;

	__asm__ volatile("svc #0x80"
	    : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5),
	      "+r"(x6), "+r"(x7)
	    : "r"(x16)
	    : "memory", "cc");
	return ((kern_return_t)x0);
}

/* IOConnectTrap4 */
static kern_return_t
connect_trap4(mach_port_t conn, uint32_t index, uint64_t p1, uint64_t p2,
    uint64_t p3, uint64_t p4)
{
	register uint64_t x0 __asm__("x0") = conn;
	register uint64_t x1 __asm__("x1") = index;
	register uint64_t x2 __asm__("x2") = p1;
	register uint64_t x3 __asm__("x3") = p2;
	register uint64_t x4 __asm__("x4") = p3;
	register uint64_t x5 __asm__("x5") = p4;
	register uint64_t x6 __asm__("x6") = 0;
	register uint64_t x7 __asm__("x7") = 0;
	register int64_t x16 __asm__("x16") = -100;

	__asm__ volatile("svc #0x80"
	    : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5),
	      "+r"(x6), "+r"(x7)
	    : "r"(x16)
	    : "memory", "cc");
	return ((kern_return_t)x0);
}

/* libkern binary serialization: a dictionary of n numbers (32 bits) */
static uint32_t
numdict(char *buf, const char *const *keys, const uint32_t *vals, int n)
{
	uint32_t *w = (uint32_t *)buf, k = 0, len;
	int i;

	w[k++] = 0x000000d3;
	w[k++] = 0x80000000 | 0x01000000 | n;
	for (i = 0; i < n; i++) {
		len = strlen(keys[i]) + 1;
		w[k++] = 0x08000000 | len;
		memset(&w[k], 0, (len + 3) & ~3);
		memcpy(&w[k], keys[i], len);
		k += (len + 3) / 4;
		w[k++] = (i == n - 1 ? 0x80000000 : 0) | 0x04000000 | 32;
		w[k++] = vals[i];
		w[k++] = 0;
	}
	return (k * 4);
}

/*
 * IOSurfaceRoot as IOSurface.framework uses it (darwin_iosurface.c): the
 * limits (method 13), a surface made from properties (0) and mapped into
 * the caller, the same one by ID (4) and by a port (35, 34) answered
 * "held already" (-1), the seed across lock and unlock (traps 2, 3), and
 * release (trap 5) taking the mapping away.
 */
static void
iosurface(mach_port_t main_port)
{
	static const char *const keys[] = { "IOSurfaceWidth",
	    "IOSurfaceHeight", "IOSurfaceBytesPerElement",
	    "IOSurfacePixelFormat" };
	static const uint32_t vals[] = { 64, 32, 4, 0x42475241 };
	NDR_record_t ndr = NDR_record;
	io_struct_inband_t sout, sin;
	mach_msg_type_number_t soutcnt, scnt;
	mach_vm_size_t oolsize;
	mach_port_t conn = MACH_PORT_NULL, root;
	kern_return_t kr, result;
	uint64_t in[2], out[2], base;
	uint32_t id, seed, seed2, cnt, nin;
	volatile uint32_t *px;
	char m[256];

	cnt = match1(m, "IOProviderClass", "IOSurfaceRoot", NULL, 0);
	expect(io_service_get_matching_service_bin(main_port, m, cnt, &root) ==
	    KERN_SUCCESS && io_service_open_extended(root, mach_task_self(), 0,
	    ndr, NULL, 0, &result, &conn) == KERN_SUCCESS && result == 0,
	    "IOSurfaceRoot: opens");

	soutcnt = 40;
	scnt = 0;
	oolsize = 0;
	kr = io_connect_method(conn, 13, NULL, 0, NULL, 0, 0, 0, sout,
	    &soutcnt, out, &scnt, 0, &oolsize);
	expect(kr == KERN_SUCCESS && soutcnt == 40 &&
	    *(uint16_t *)(sout + 34) == 1 && *(uint32_t *)(sout + 4) == 64,
	    "method 13: the limits, version 1, rows aligned to 64");

	/*
	 * Rows as the client sized them, when Metal takes them (multiples of
	 * 16 bytes): macOS unpacks images into surfaces with the length it
	 * asked for (1056 for 260 pixels), not the one it got.
	 */
	{
		static const char *const rkeys[] = { "IOSurfaceWidth",
		    "IOSurfaceHeight", "IOSurfaceBytesPerElement",
		    "IOSurfacePixelFormat", "IOSurfaceBytesPerRow" };
		static const uint32_t rows[][3] = {	/* width, asked, got */
			{ 260, 1056, 1056 }, { 500, 2016, 2016 },
			{ 260, 1040, 1040 }, { 260, 1088, 1088 },
			{ 34, 136, 192 },
		};
		char what[96];

		for (uint32_t i = 0; i < 5; i++) {
			const uint32_t rvals[] = { rows[i][0], 32, 4,
			    0x42475241, rows[i][1] };

			nin = numdict(sin, rkeys, rvals, 5);
			in[0] = 0;
			soutcnt = 3176;
			scnt = 0;
			kr = io_connect_method(conn, 0, in, 1, sin, nin, 0, 0,
			    sout, &soutcnt, out, &scnt, 0, &oolsize);
			snprintf(what, sizeof(what), "method 0: rows of %u "
			    "bytes asked for: %u", rows[i][1], rows[i][2]);
			expect(kr == KERN_SUCCESS &&
			    *(uint64_t *)(sout + 56) == rows[i][2], what);
			if (kr == KERN_SUCCESS) {
				id = *(uint32_t *)(sout + 24);
				(void)connect_trap(conn, 4, id, 0, 0);
				(void)connect_trap(conn, 5, id, 0, 0);
			}
		}
	}

	nin = numdict(sin, keys, vals, 4);
	in[0] = 0;
	soutcnt = 3176;
	scnt = 0;
	kr = io_connect_method(conn, 0, in, 1, sin, nin, 0, 0, sout, &soutcnt,
	    out, &scnt, 0, &oolsize);
	base = *(uint64_t *)sout;
	id = *(uint32_t *)(sout + 24);
	expect(kr == KERN_SUCCESS && soutcnt == 3176 && base != 0 &&
	    base != (uint64_t)-1 && id != 0 &&
	    *(uint64_t *)(sout + 40) == 64 && *(uint64_t *)(sout + 48) == 32 &&
	    *(uint64_t *)(sout + 56) == 256 &&
	    *(uint64_t *)(sout + 32) == 256 * 32 &&
	    *(uint32_t *)(sout + 72) == 0x42475241 &&
	    *(uint16_t *)(sout + 96) == 4 &&
	    *(uint64_t *)(sout + 8) == base + 16384,
	    "method 0: a 64x32 BGRA surface, mapped, its state page after it "
	    "(the pixels take 16K blocks, for the GPU)");
	if (kr != KERN_SUCCESS || base == 0 || base == (uint64_t)-1)
		return;
	px = (volatile uint32_t *)base;
	px[0] = 0x11223344;
	px[64 * 32 - 1] = 0x55667788;
	expect(px[0] == 0x11223344 && px[64 * 32 - 1] == 0x55667788 &&
	    *(uint64_t *)(uintptr_t)*(uint64_t *)(sout + 8) == id,
	    "its pixels are writable; the state page has its ID");

	in[0] = id;
	soutcnt = 3176;
	scnt = 0;
	kr = io_connect_method(conn, 4, in, 1, NULL, 0, 0, 0, sout, &soutcnt,
	    out, &scnt, 0, &oolsize);
	expect(kr == KERN_SUCCESS && *(uint64_t *)sout == (uint64_t)-1 &&
	    *(uint32_t *)(sout + 24) == id,
	    "method 4: by ID, held already (-1)");

	in[0] = id;
	in[1] = 0;
	scnt = 1;
	soutcnt = 0;
	kr = io_connect_method(conn, 35, in, 2, NULL, 0, 0, 0, sout, &soutcnt,
	    out, &scnt, 0, &oolsize);
	expect(kr == KERN_SUCCESS && scnt == 1 && MACH_PORT_VALID(out[0]),
	    "method 35: a port for it");
	in[0] = out[0];
	soutcnt = 3176;
	scnt = 0;
	kr = io_connect_method(conn, 34, in, 1, NULL, 0, 0, 0, sout, &soutcnt,
	    out, &scnt, 0, &oolsize);
	expect(kr == KERN_SUCCESS && *(uint32_t *)(sout + 24) == id,
	    "method 34: the same surface from the port");
	mach_port_deallocate(mach_task_self(), (mach_port_t)in[0]);

	seed = seed2 = 0xffffffff;
	expect(connect_trap(conn, 2, id, 0, (uint64_t)&seed) == KERN_SUCCESS &&
	    connect_trap(conn, 3, id, 0, (uint64_t)&seed2) == KERN_SUCCESS &&
	    seed2 == seed + 1,
	    "traps 2, 3: lock, and an unlock that bumps the seed");

	/*
	 * One client object, however often it was looked up.  It goes (trap 4),
	 * and another is made before the first one's trap 5.
	 */
	kr = connect_trap(conn, 4, id, 0, 0);
	in[0] = id;
	soutcnt = 3176;
	scnt = 0;
	expect(kr == KERN_SUCCESS && io_connect_method(conn, 4, in, 1, NULL, 0,
	    0, 0, sout, &soutcnt, out, &scnt, 0, &oolsize) == KERN_SUCCESS &&
	    *(uint64_t *)sout == base && *(uint64_t *)(sout + 16) != 0,
	    "trap 4: the next lookup has the addresses again");
	expect(connect_trap(conn, 5, id, 0, 0) != KERN_SUCCESS &&
	    px[0] == 0x11223344,
	    "trap 5: for the first object, the second keeps the mapping");
	expect(connect_trap(conn, 4, id, 0, 0) == KERN_SUCCESS &&
	    connect_trap(conn, 5, id, 0, 0) == KERN_SUCCESS &&
	    connect_trap(conn, 5, id, 0, 0) != KERN_SUCCESS,
	    "traps 4, 5: released, then not found");
	/* the port's hold goes on a kernel taskqueue: wait a little for it */
	for (cnt = 0; cnt < 100; cnt++) {
		in[0] = id;
		soutcnt = 3176;
		scnt = 0;
		kr = io_connect_method(conn, 4, in, 1, NULL, 0, 0, 0, sout,
		    &soutcnt, out, &scnt, 0, &oolsize);
		if (kr != KERN_SUCCESS)
			break;
		connect_trap(conn, 5, id, 0, 0);
		usleep(10000);
	}
	expect(kr != KERN_SUCCESS, "and gone once its port's last right went");
	io_service_close(conn);
}

static sigjmp_buf fault_jmp;

static void
fault_handler(int sig __unused)
{

	siglongjmp(fault_jmp, 1);
}

/* Whether a 32-bit store to p faults. */
static int
store_faults(volatile uint32_t *p)
{
	struct sigaction sa, osegv, obus;
	volatile int faulted = 0;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = fault_handler;
	sigaction(SIGSEGV, &sa, &osegv);
	sigaction(SIGBUS, &sa, &obus);
	if (sigsetjmp(fault_jmp, 1) == 0)
		*p = 0;
	else
		faulted = 1;
	sigaction(SIGSEGV, &osegv, NULL);
	sigaction(SIGBUS, &obus, NULL);
	return (faulted);
}

/*
 * The paravirtual GPU's dirty ring (darwin_pvgpu.c), as Metal's
 * -[AppleParavirtDevice setupDirtyRing] and addDirtyResource use it: trap
 * 0x101 maps it and copies out three pointers (RO {tail, capacity}, RW
 * {head}, the ring of 24-byte entries); the RO part is read-only; the guest
 * writes an entry and adds 1 to head; trap 0x102 drains (tail = head).
 */
static void
dirtyring(mach_port_t main_port)
{
	NDR_record_t ndr = NDR_record;
	mach_port_t gpu, conn = MACH_PORT_NULL;
	kern_return_t result;
	uint64_t ro = 0, rw = 0, ring = 0, ro2 = 0, rw2 = 0, ring2 = 0;
	volatile uint32_t *r, *w, *e;
	mach_msg_type_number_t cnt;
	char m[256];

	cnt = match1(m, "IOProviderClass", "AppleParavirtGPU", NULL, 0);
	expect(io_service_get_matching_service_bin(main_port, m, cnt, &gpu) ==
	    KERN_SUCCESS && io_service_open_extended(gpu, mach_task_self(), 5,
	    ndr, NULL, 0, &result, &conn) == KERN_SUCCESS && result == 0,
	    "AppleParavirtGPU: opens (type 5, Metal's)");
	expect(connect_trap(conn, 0x102, 0, 0, 0) != KERN_SUCCESS,
	    "trap 0x102 before the ring exists: refused");
	expect(connect_trap(conn, 0x101, (uint64_t)&ro, (uint64_t)&rw,
	    (uint64_t)&ring) == KERN_SUCCESS && ro != 0 && rw != 0 &&
	    ring != 0, "trap 0x101: the dirty ring's three pointers");
	if (ro == 0 || rw == 0 || ring == 0)
		return;
	r = (volatile uint32_t *)ro;
	w = (volatile uint32_t *)rw;
	e = (volatile uint32_t *)ring;
	expect(r[0] == 0 && r[1] == 1024 && w[0] == 0,
	    "an empty ring of 1024 entries");
	expect(store_faults(r) && !store_faults(e + 1023 * 6 + 5),
	    "the RO part is read-only, the ring's last entry writable");
	e[0] = 7;
	e[1] = 3;
	*(volatile uint64_t *)(e + 2) = 0x1122334455667788ULL;
	*(volatile uint64_t *)(e + 4) = 42;
	__atomic_fetch_add(w, 1, __ATOMIC_ACQ_REL);
	expect(connect_trap(conn, 0x102, 0, 0, 0) == KERN_SUCCESS &&
	    __atomic_load_n(r, __ATOMIC_ACQUIRE) == 1,
	    "an entry, head 1, trap 0x102: drained, tail 1");
	expect(connect_trap(conn, 0x101, (uint64_t)&ro2, (uint64_t)&rw2,
	    (uint64_t)&ring2) == KERN_SUCCESS && ro2 == ro && rw2 == rw &&
	    ring2 == ring, "trap 0x101 again: the same ring");
	expect(connect_trap(conn, 0x1ff, 0, 0, 0) != KERN_SUCCESS,
	    "a trap it doesn't have: refused");

	/* IOGPU.framework's command and notification queues */
	{
		io_struct_inband_t sin, sout;
		mach_msg_type_number_t soutcnt = 16, scnt = 0;
		mach_vm_size_t oolsize = 0;
		uint64_t in[2], out[2], cq;
		volatile uint32_t *dq;
		uint32_t nq;
		kern_return_t kr;

		/* 0: the GPU's driver reads a resource's status at NULL */
		memset(sout, 0xff, 536);
		soutcnt = 536;
		kr = io_connect_method(conn, 2, NULL, 0, NULL, 0, 0, 0, sout,
		    &soutcnt, out, &scnt, 0, &oolsize);
		expect(kr == KERN_SUCCESS && soutcnt == 536 &&
		    *(uint32_t *)(sout + 8) == 128 &&
		    *(uint32_t *)(sout + 16) == 0 &&
		    *(uint32_t *)(sout + 20) == 0,
		    "method 2: 128 bytes of client shared memory are private");
		soutcnt = 16;
		scnt = 0;
		kr = io_connect_method(conn, 6, NULL, 0, NULL, 0, 0, 0, sout,
		    &soutcnt, out, &scnt, 0, &oolsize);
		in[0] = *(uint64_t *)sout;
		in[1] = *(uint64_t *)(sout + 8);
		soutcnt = 16;
		expect(kr == KERN_SUCCESS && in[0] != 0 && in[1] > in[0] &&
		    io_connect_method(conn, 6, NULL, 0, NULL, 0, 0, 0, sout,
		    &soutcnt, out, &scnt, 0, &oolsize) == KERN_SUCCESS &&
		    *(uint64_t *)sout >= in[1],
		    "method 6: a group of trace IDs, not 0; the next one after");
		soutcnt = 16;
		memset(sin, 0, 1032);
		kr = io_connect_method(conn, 7, NULL, 0, sin, 1032, 0, 0, sout,
		    &soutcnt, out, &scnt, 0, &oolsize);
		cq = *(uint64_t *)sout;
		expect(kr == KERN_SUCCESS && soutcnt == 16 && cq != 0,
		    "method 7: a command queue, its ID not 0");
		in[0] = 256;
		in[1] = 40;
		soutcnt = 16;
		scnt = 0;
		kr = io_connect_method(conn, 16, in, 2, NULL, 0, 0, 0, sout,
		    &soutcnt, out, &scnt, 0, &oolsize);
		dq = (volatile uint32_t *)*(uint64_t *)sout;
		nq = *(uint32_t *)(sout + 8);
		expect(kr == KERN_SUCCESS && soutcnt == 16 && dq != NULL &&
		    nq != 0 && nq != cq && dq[0] == 256 * 44 && dq[1] == 0 &&
		    dq[2] == 0, "method 16: an empty IODataQueue of 256 x 40, "
		    "mapped");
		in[0] = cq;
		in[1] = nq;
		scnt = 0;
		soutcnt = 0;
		expect(io_connect_method(conn, 28, in, 2, NULL, 0, 0, 0, sout,
		    &soutcnt, out, &scnt, 0, &oolsize) == KERN_SUCCESS,
		    "method 28: the command queue's notification queue");

		/*
		 * A submission (trap 0) completes at once: the notification
		 * queue's port (reference: its ID) gets a wakeup, the queue
		 * the scheduled and completed blocks, 40 bytes each.
		 */
		{
			mach_port_t np;
			uint8_t sub[48];
			uint32_t stamp = 0;
			struct {
				mach_msg_header_t h;
				char pad[64];
			} msg;

			mach_port_allocate(mach_task_self(),
			    MACH_PORT_RIGHT_RECEIVE, &np);
			mach_port_insert_right(mach_task_self(), np, np,
			    MACH_MSG_TYPE_MAKE_SEND);
			kr = io_connect_set_notification_port(conn, 0, np, nq);
			memset(sub, 0, sizeof(sub));
			*(uint64_t *)(sub + 0x10) = 0x1111;
			*(uint64_t *)(sub + 0x18) = 0x2222;
			expect(kr == KERN_SUCCESS && connect_trap4(conn, 0, cq,
			    sizeof(sub), (uint64_t)sub, (uint64_t)&stamp) ==
			    KERN_SUCCESS && stamp != 0,
			    "trap 0: a command buffer submitted");
			expect(mach_msg(&msg.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT,
			    0, sizeof(msg), np, 1000, MACH_PORT_NULL) ==
			    KERN_SUCCESS && msg.h.msgh_id == 0,
			    "its notification queue's port is woken");
			expect(dq[1] == 0 && dq[2] == 2 * 44 &&
			    dq[3] == 40 && *(uint64_t *)(dq + 4) == 0x1111 &&
			    dq[14] == 40 && *(uint64_t *)(dq + 15) == 0x2222 &&
			    dq[3 + 7] == 0 && dq[14 + 7] == 0,
			    "the queue: the scheduled, then the completed "
			    "block, status 0");
			mach_port_mod_refs(mach_task_self(), np,
			    MACH_PORT_RIGHT_RECEIVE, -1);
		}

		/* method 9: a 4 KB buffer (type 0), then an IOSurface's (0x82) */
		memset(sin, 0, 160);
		*(uint64_t *)(sin + 72) = 4096;
		soutcnt = 88;
		scnt = 0;
		kr = io_connect_method(conn, 9, NULL, 0, sin, 160, 0, 0, sout,
		    &soutcnt, out, &scnt, 0, &oolsize);
		{
			uint64_t va = *(uint64_t *)sout;
			volatile uint32_t *cpu =
			    (volatile uint32_t *)*(uint64_t *)(sout + 8);
			volatile uint32_t *sh =
			    (volatile uint32_t *)*(uint64_t *)(sout + 16);
			uint32_t id = *(uint32_t *)(sout + 36);

			expect(kr == KERN_SUCCESS && soutcnt == 88 && cpu != NULL &&
			    va == (uint64_t)cpu && sh != NULL && id != 0 &&
			    *(uint64_t *)(sout + 80) == 4096 && cpu[0] == 0 &&
			    cpu[1023] == 0 && sh[63] == 0 && !store_faults(cpu) &&
			    !store_faults(cpu + 1023) && !store_faults(sh),
			    "method 9: a 4 KB buffer, mapped and zeroed, its GPU "
			    "address, client shared memory, an ID");
			memset(sin, 0, 160);
			*(uint32_t *)sin = 0x82;
			*(uint32_t *)(sin + 0x38) = 1;
			soutcnt = 88;
			kr = io_connect_method(conn, 9, NULL, 0, sin, 160, 0, 0,
			    sout, &soutcnt, out, &scnt, 0, &oolsize);
			expect(kr == KERN_SUCCESS && *(uint64_t *)sout != 0 &&
			    *(uint64_t *)sout != va && *(uint64_t *)(sout + 8) ==
			    0 && *(uint64_t *)(sout + 16) != (uint64_t)sh &&
			    *(uint64_t *)(sout + 16) != 0 &&
			    *(uint32_t *)(sout + 36) == id + 1,
			    "method 9: an IOSurface texture: no memory, a GPU "
			    "address and client shared slot of its own, the next "
			    "ID");
		}

		/* methods 14, 15: device shmem, 16 KB, then gone */
		in[0] = 0x4000;
		in[1] = 0;
		soutcnt = 16;
		scnt = 0;
		kr = io_connect_method(conn, 14, in, 2, NULL, 0, 0, 0, sout,
		    &soutcnt, out, &scnt, 0, &oolsize);
		{
			volatile uint32_t *sh =
			    (volatile uint32_t *)*(uint64_t *)sout;
			uint32_t id = *(uint32_t *)(sout + 12);

			expect(kr == KERN_SUCCESS && sh != NULL &&
			    *(uint32_t *)(sout + 8) == 0x4000 && id != 0 &&
			    !store_faults(sh) && !store_faults(sh + 0x4000 / 4 - 1),
			    "method 14: 16 KB of device shmem, mapped, its ID");
			in[0] = id;
			scnt = 0;
			soutcnt = 0;
			kr = io_connect_method(conn, 15, in, 1, NULL, 0, 0, 0,
			    sout, &soutcnt, out, &scnt, 0, &oolsize);
			expect(kr == KERN_SUCCESS && store_faults(sh) &&
			    io_connect_method(conn, 15, in, 1, NULL, 0, 0, 0,
			    sout, &soutcnt, out, &scnt, 0, &oolsize) !=
			    KERN_SUCCESS,
			    "method 15: destroyed and unmapped; again: not found");
		}
	}
	io_service_close(conn);
}

/*
 * IOHIDSystem as SkyLight sets it up (darwin_hid.c): the server
 * connection, createShmem, setEventsEnable, the global memory (EvOffsets
 * and EvGlobals, version 4, an empty event queue), a virtual display; the
 * param connection once the memory exists; and what it won't do.
 */
static void
hidsystem(mach_port_t main_port)
{
	NDR_record_t ndr = NDR_record;
	char m[4096];
	mach_port_t conn, param;
	io_object_t hid, svc;
	io_string_t path;
	mach_msg_type_number_t cnt, ocnt;
	mach_vm_address_t addr = 0;
	mach_vm_size_t size = 0;
	io_buf_ptr_t ool;
	uint64_t clicktime;
	kern_return_t kr, result;
	uint64_t in[2], out[2];
	uint32_t nout;
	volatile int32_t *evo, *evg;

	cnt = match1(m, "IOProviderClass", "IOHIDSystem", NULL, 0);
	expect(io_service_get_matching_service_bin(main_port, m, cnt, &hid) ==
	    KERN_SUCCESS && io_registry_entry_get_path(hid, "IOService", path) ==
	    KERN_SUCCESS && strcmp(path, "IOService:/IOResources/IOHIDSystem") ==
	    0, "IOHIDSystem under IOResources");
	kr = io_service_open_extended(hid, mach_task_self(), 0, ndr, NULL, 0,
	    &result, &conn);
	expect(kr == KERN_SUCCESS && result == KERN_SUCCESS,
	    "IOServiceOpen of it, kIOHIDServerConnectType");
	in[0] = 4;
	expect(scalar_call(conn, 0, in, 1, NULL, NULL) == KERN_SUCCESS,
	    "createShmem(kIOHIDCurrentShmemVersion)");
	in[0] = 1;
	expect(scalar_call(conn, 1, in, 1, NULL, NULL) == KERN_SUCCESS,
	    "setEventsEnable(true)");
	kr = io_connect_map_memory_into_task(conn, 0, mach_task_self(), &addr,
	    &size, 1 /* kIOMapAnywhere */);
	evo = (volatile int32_t *)addr;
	evg = (volatile int32_t *)(addr + 8);
	expect(kr == KERN_SUCCESS && addr != 0 && size >= 8 + 23264 &&
	    evo[0] == 8 && evg[44 / 4] == 4 && evg[48 / 4] == 23264 &&
	    evg[212 / 4] == 1 && evg[216 / 4] == 1 && evg[4 / 4] == 13,
	    "its global memory: EvOffsets, EvGlobals version 4, an empty queue");
	nout = 1;
	out[0] = 0;
	expect(scalar_call(conn, 7, NULL, 0, out, &nout) == KERN_SUCCESS &&
	    nout == 1 && out[0] >= 256, "extRegisterVirtualDisplay: a token");
	expect(scalar_call(conn, 99, NULL, 0, NULL, NULL) ==
	    kIOReturnUnsupported, "a method it doesn't have: unsupported");
	kr = io_service_open_extended(hid, mach_task_self(), 1, ndr, NULL, 0,
	    &result, &param);
	nout = 1;
	in[0] = 1;
	expect(kr == KERN_SUCCESS && result == KERN_SUCCESS &&
	    scalar_call(param, 5, in, 1, out, &nout) == KERN_SUCCESS &&
	    nout == 1 && scalar_call(param, 0, in, 1, NULL, NULL) ==
	    kIOReturnUnsupported,
	    "the param connection: its methods, not the server's 0-2");
	/*
	 * IOHIDGetParameter's path (IOHIDCopyCFTypeParameter): the param
	 * connection's service, then its HIDParameters; without them it asks
	 * WindowServer's own HID event system, which deadlocks WindowServer.
	 */
	clicktime = 500000000;
	size = sizeof(m);
	ool = NULL;
	ocnt = 0;
	expect(io_connect_get_service(param, &svc) == KERN_SUCCESS &&
	    entry_id(svc) == entry_id(hid) &&
	    io_registry_entry_get_properties_bin_buf(svc, (mach_vm_address_t)m,
	    &size, &ool, &ocnt) == KERN_SUCCESS && ool == NULL &&
	    memmem_ok(m, size, "HIDParameters", 14) &&
	    memmem_ok(m, size, "HIDClickTime", 13) &&
	    memmem_ok(m, size, (const char *)&clicktime, 8),
	    "its service has HIDParameters, with HIDClickTime (500 ms)");
	kr = io_service_open_extended(hid, mach_task_self(), 3, ndr, NULL, 0,
	    &result, &param);
	expect(kr == KERN_SUCCESS && result == kIOReturnUnsupported,
	    "kIOHIDEventSystemConnectType: unsupported");
	expect(io_connect_unmap_memory_from_task(conn, 0, mach_task_self(),
	    addr) == KERN_SUCCESS && io_connect_unmap_memory_from_task(conn, 0,
	    mach_task_self(), addr) != KERN_SUCCESS,
	    "unmapping it, once");
	expect(io_service_close(conn) == KERN_SUCCESS, "close");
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

	/* xnu: a path's "/" is the root's first child in the plane */
	expect(io_registry_entry_from_path(main_port, "IOService:/",
	    &pe) == KERN_SUCCESS && io_object_get_class(pe, name) ==
	    KERN_SUCCESS && strcmp(name, "IOPlatformExpertDevice") == 0 &&
	    io_registry_entry_get_name(pe, name) == KERN_SUCCESS &&
	    strcmp(name, "J815AP") == 0 &&
	    io_registry_entry_get_path(pe, "IOService", path) ==
	    KERN_SUCCESS && strcmp(path, "IOService:/") == 0,
	    "IOService:/ is the platform expert, J815AP");
	expect(io_registry_entry_from_path(main_port, "IOService:/J815AP",
	    &o) == kIOReturnNotFound && io_registry_entry_from_path(main_port,
	    "IOService:IOResources", &o) == kIOReturnNotFound,
	    "paths start below it, and with a slash (no aliases)");
	expect(io_registry_entry_from_path(main_port, "IODeviceTree:/", &o) ==
	    KERN_SUCCESS && entry_id(o) == entry_id(pe),
	    "IODeviceTree:/ is device-tree, the same entry");
	expect(io_registry_entry_from_path(main_port,
	    "IODeviceTree:/arm-io/gpu", &o) == KERN_SUCCESS &&
	    io_object_get_class(o, name) == KERN_SUCCESS &&
	    strcmp(name, "AppleARMIODevice") == 0 &&
	    io_registry_entry_get_path(o, "IODeviceTree", path) ==
	    KERN_SUCCESS && strcmp(path, "IODeviceTree:/arm-io/gpu") == 0,
	    "IODeviceTree:/arm-io/gpu, the paravirtual GPU's device");
	expect(io_object_conforms_to(pe, "IOService", &b) == KERN_SUCCESS &&
	    b && io_object_conforms_to(pe, "IOResources", &b) ==
	    KERN_SUCCESS && !b, "its class conforms to IOService only");
	expect(io_registry_entry_get_name_in_plane(pe, "IODeviceTree", name) ==
	    KERN_SUCCESS && strcmp(name, "device-tree") == 0,
	    "its name in IODeviceTree is device-tree");

	expect(io_registry_entry_from_path(main_port,
	    "IOPower:/IOPowerConnection/IOPMrootDomain", &pm) == KERN_SUCCESS &&
	    io_registry_entry_get_path(pm, "IOService", path) == KERN_SUCCESS &&
	    strcmp(path, "IOService:/IOPMrootDomain") == 0,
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
	/*
	 * and IOHIDSystem, IOTimeSyncRootService and its three, IORootParent,
	 * arm-io, gpu, AppleParavirtGPU, its framebuffer and host,
	 * IOSurfaceRoot, IOBluetoothHCIController, BootPolicy, AppleKeyStore
	 */
	nservices = 19 + 2 * nether;
	printf("  %d Ethernet interfaces, %d services\n", nether, nservices);
	cnt = match1(m, "IOProviderClass", "IOService", NULL, 0);
	expect(io_service_get_matching_services_bin(main_port, m, cnt, &it) ==
	    KERN_SUCCESS && count(it) == nservices, "every service");
	expect(io_iterator_reset(it) == KERN_SUCCESS &&
	    count(it) == nservices, "and the same again after a reset");

	expect(io_registry_entry_get_child_iterator(root, "IOService", &it) ==
	    KERN_SUCCESS && count(it) == 1,
	    "the root's IOService child: the platform expert (xnu's "
	    "gIOServiceRoot)");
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
	    "IOService:/", &o) == kIOReturnNotPrivileged,
	    "the task port as the main port: kIOReturnNotPrivileged");

	hidsystem(main_port);
	iosurface(main_port);

	/* clocksyncd's: a stub user client, every call succeeds, zeroed */
	cnt = match1(m, "IOProviderClass", "IOTimeSyncDaemonService", NULL, 0);
	{
		uint64_t out[2] = { 7, 7 };
		uint32_t nout = 2;

		expect(io_service_get_matching_service_bin(main_port, m, cnt,
		    &o) == KERN_SUCCESS && io_registry_entry_get_path(o,
		    "IOService", path) == KERN_SUCCESS && strcmp(path,
		    "IOService:/IOResources/IOTimeSyncRootService/"
		    "IOTimeSyncDaemonService") == 0 &&
		    io_service_open_extended(o, mach_task_self(), 0, ndr, NULL,
		    0, &result, &conn) == KERN_SUCCESS && result ==
		    KERN_SUCCESS && scalar_call(conn, 3, NULL, 0, out, &nout) ==
		    KERN_SUCCESS && nout == 2 && out[0] == 0 && out[1] == 0 &&
		    io_service_close(conn) == KERN_SUCCESS,
		    "IOTimeSyncDaemonService: opens, a call gives zeros");
	}

	/*
	 * bluetoothd's MacUserClient: IOServiceNameMatching, then opens
	 * connect type 0 (darwin_bluetooth.c)
	 */
	cnt = match1(m, "IONameMatch", "IOBluetoothHCIController", NULL, 0);
	expect(io_service_get_matching_service_bin(main_port, m, cnt, &o) ==
	    KERN_SUCCESS && io_registry_entry_get_path(o, "IOService", path) ==
	    KERN_SUCCESS && strcmp(path,
	    "IOService:/IOResources/IOBluetoothHCIController") == 0 &&
	    io_service_open_extended(o, mach_task_self(), 0, ndr, NULL, 0,
	    &result, &conn) == KERN_SUCCESS && result == KERN_SUCCESS &&
	    io_service_close(conn) == KERN_SUCCESS,
	    "IOBluetoothHCIController: by name, under IOResources, opens");

	/*
	 * libbootpolicy: IOServiceMatching("BootPolicy"), connect type 0,
	 * struct method 0 (darwin_bootpolicy.c -> apple_sep's pnon). Root
	 * only. The OIC read (0x26: 32 bytes in, 0x1024 out of line) answers
	 * with a "hrPB" frame, or kIOReturnNotReady without a ready enclave;
	 * store_oic (0x1d) never reaches the enclave.
	 */
	cnt = match1(m, "IOProviderClass", "BootPolicy", NULL, 0);
	if (io_service_get_matching_service_bin(main_port, m, cnt, &o) !=
	    KERN_SUCCESS || io_registry_entry_get_path(o, "IOService", path) !=
	    KERN_SUCCESS || strcmp(path, "IOService:/IOResources/BootPolicy") !=
	    0)
		expect(0, "BootPolicy: under IOResources");
	else if (geteuid() != 0)
		expect(io_service_open_extended(o, mach_task_self(), 0, ndr,
		    NULL, 0, &result, &conn) == KERN_SUCCESS &&
		    result == (kern_return_t)0xe00002c1,
		    "BootPolicy: not for a non-root caller (NotPrivileged)");
	else {
		io_struct_inband_t sout;
		mach_msg_type_number_t soutcnt;
		mach_vm_size_t oolsize;
		uint32_t req[8];
		uint8_t *reply;
		uint64_t dummy[1];
		mach_msg_type_number_t scnt;

		reply = calloc(1, 0x1024);
		memset(req, 0, sizeof(req));
		memcpy(req, "hcPB", 4);
		req[1] = 0x26;
		expect(io_service_open_extended(o, mach_task_self(), 0, ndr,
		    NULL, 0, &result, &conn) == KERN_SUCCESS && result ==
		    KERN_SUCCESS, "BootPolicy: root opens connect type 0");
		soutcnt = 0;
		scnt = 0;
		oolsize = 0x1024;
		kr = io_connect_method(conn, 0, NULL, 0, (char *)req,
		    sizeof(req), 0, 0, sout, &soutcnt, dummy, &scnt,
		    (mach_vm_address_t)(uintptr_t)reply, &oolsize);
		printf("  OIC read: %#x, %ju bytes\n", kr, (uintmax_t)oolsize);
		expect((kr == KERN_SUCCESS && oolsize >= 32 &&
		    memcmp(reply, "hrPB", 4) == 0) ||
		    kr == (kern_return_t)0xe00002d8,	/* MIG: no outputs */
		    "BootPolicy: the OIC read gives a reply frame, or NotReady");
		req[1] = 0x1d;
		soutcnt = 0;
		scnt = 0;
		oolsize = 0x1024;
		kr = io_connect_method(conn, 0, NULL, 0, (char *)req,
		    sizeof(req), 0, 0, sout, &soutcnt, dummy, &scnt,
		    (mach_vm_address_t)(uintptr_t)reply, &oolsize);
		expect(kr == (kern_return_t)0xe00002e2 ||
		    kr == (kern_return_t)0xe00002d8,
		    "BootPolicy: store_oic is refused (NotPermitted/NotReady)");
		io_service_close(conn);
		free(reply);
	}

	/*
	 * libaks: IOService:/IOResources/AppleKeyStore, connect type 0, the
	 * selector 0 probe, then selector 43 (darwin_keystore.c -> apple_sep's
	 * sks): the OIK's public half, {o: oskgp, skg: 2, skt: 6} on keybag
	 * -1, gives the raw P-384 point (04 X Y, 97 bytes: the OIC leaf's key)
	 * or kIOReturnNotReady without an enclave; a
	 * ref-key create ("oc") never reaches it.
	 */
	{
		static const uint8_t oskgp[] = { 0x31, 0x20,
		    0x30, 0x0a, 0x0c, 0x01, 'o', 0x0c, 0x05, 'o', 's', 'k', 'g',
		    'p',
		    0x30, 0x08, 0x0c, 0x03, 's', 'k', 'g', 0x02, 0x01, 0x02,
		    0x30, 0x08, 0x0c, 0x03, 's', 'k', 't', 0x02, 0x01, 0x06 };
		static const uint8_t oc[] = { 0x31, 0x09,
		    0x30, 0x07, 0x0c, 0x01, 'o', 0x0c, 0x02, 'o', 'c' };
		io_struct_inband_t sout;
		mach_msg_type_number_t soutcnt, scnt;
		mach_vm_size_t oolsize;
		uint64_t bag = (uint64_t)(int64_t)-1, dummy[1];
		uint8_t *reply = calloc(1, 0x8000);

		o = MACH_PORT_NULL;
		expect(io_registry_entry_from_path(main_port,
		    "IOService:/IOResources/AppleKeyStore", &o) ==
		    KERN_SUCCESS && o != MACH_PORT_NULL &&
		    io_service_open_extended(o, mach_task_self(), 0, ndr, NULL,
		    0, &result, &conn) == KERN_SUCCESS && result ==
		    KERN_SUCCESS && scalar_call(conn, 0, NULL, 0, NULL, NULL) ==
		    KERN_SUCCESS,
		    "AppleKeyStore: by path, opens, the selector 0 probe");
		soutcnt = scnt = 0;
		oolsize = 0x8000;
		kr = io_connect_method(conn, 43, &bag, 1, (char *)oskgp,
		    sizeof(oskgp), 0, 0, sout, &soutcnt, dummy, &scnt,
		    (mach_vm_address_t)(uintptr_t)reply, &oolsize);
		printf("  OIK public key: %#x, %ju bytes\n", kr,
		    (uintmax_t)oolsize);
		expect((kr == KERN_SUCCESS && oolsize == 97 && reply[0] == 0x04) ||
		    kr == (kern_return_t)0xe00002d8,
		    "AppleKeyStore: oskgp gives a P-384 point, or NotReady");
		soutcnt = scnt = 0;
		oolsize = 0x8000;
		kr = io_connect_method(conn, 43, &bag, 1, (char *)oc,
		    sizeof(oc), 0, 0, sout, &soutcnt, dummy, &scnt,
		    (mach_vm_address_t)(uintptr_t)reply, &oolsize);
		expect(kr == (kern_return_t)0xe00002e2 ||
		    kr == (kern_return_t)0xe00002d8,
		    "AppleKeyStore: a ref-key create is refused");
		io_service_close(conn);
		free(reply);
	}

	/* IOMobileFramebuffer.framework's getDisplayListNumber and match */
	cnt = match1(m, "IOProviderClass", "AppleParavirtGPU", NULL, 0);
	{
		char bytes[16];
		uint32_t n = sizeof(bytes);

		expect(io_service_get_matching_service_bin(main_port, m, cnt,
		    &o) == KERN_SUCCESS && io_registry_entry_get_property_bytes(o,
		    "DisplayPortCount", bytes, &n) == KERN_SUCCESS && n == 4 &&
		    *(uint32_t *)bytes == 1,
		    "AppleParavirtGPU: DisplayPortCount 1 (32 bits)");
	}
	cnt = match1(m, "IOProviderClass", "IOMobileFramebuffer", NULL, 0);
	{
		char bytes[16];
		uint32_t n = sizeof(bytes);

		expect(io_service_get_matching_service_bin(main_port, m, cnt,
		    &o) == KERN_SUCCESS && io_object_get_class(o, name) ==
		    KERN_SUCCESS && strcmp(name, "AppleParavirtFramebuffer") ==
		    0 && io_registry_entry_get_property_bytes(o, "primary",
		    bytes, &n) == KERN_SUCCESS && n == 4 &&
		    *(uint32_t *)bytes == 0,
		    "an IOMobileFramebuffer, AppleParavirtFramebuffer, primary 0");
	}
	dirtyring(main_port);

	printf("iokittest: %d/%d passed\n", passed, passed + failed);
	return (failed != 0);
}
