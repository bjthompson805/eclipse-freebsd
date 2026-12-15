/*
 * pvgputest: the paravirtual GPU's host side (darwin_pvgpu.c,
 * AppleParavirtGPUHost), as root: a guest connection (AppleParavirtGPU,
 * type 5, as Metal's) makes a command queue and a notification queue and
 * submits (trap 0); the host's user client gets the submission (method
 * 0), maps the guest's notification queue (method 2, then
 * IOConnectMapMemory), and completes it (method 1) with a status the
 * guest then finds in its queue; a second host is refused; a host that
 * goes completes what it hadn't.  Build: semtest.sh pvgputest; run as
 * root.
 */
#define	IOKIT	1
#include <mach/mach.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "iokit_user.c"

extern kern_return_t host_get_io_master(host_t, mach_port_t *);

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

static mach_msg_type_number_t
match1(char *buf, const char *key, const char *str)
{
	uint32_t *w = (uint32_t *)buf, n = 0, len;

	w[n++] = 0x000000d3;
	w[n++] = 0x80000000 | 0x01000000 | 1;
	len = strlen(key) + 1;
	w[n++] = 0x08000000 | len;
	memset(&w[n], 0, (len + 3) & ~3);
	memcpy(&w[n], key, len);
	n += (len + 3) / 4;
	len = strlen(str);
	w[n++] = 0x80000000 | 0x09000000 | len;
	memset(&w[n], 0, (len + 3) & ~3);
	memcpy(&w[n], str, len);
	n += (len + 3) / 4;
	return (n * 4);
}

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

static kern_return_t
call(mach_port_t conn, uint32_t sel, uint64_t *in, uint32_t nin,
    void *sin, uint32_t sinlen, uint64_t *out, uint32_t *nout, void *sout,
    uint32_t *soutlen)
{
	io_struct_inband_t so;
	mach_msg_type_number_t sc = soutlen != NULL ? *soutlen : 0;
	mach_msg_type_number_t oc = nout != NULL ? *nout : 0;
	mach_vm_size_t oolsize = 0;
	uint64_t dummy[16];
	kern_return_t kr;

	kr = io_connect_method(conn, sel, in, nin, sin, sinlen, 0, 0, so, &sc,
	    out != NULL ? out : dummy, &oc, 0, &oolsize);
	if (sout != NULL && soutlen != NULL)
		memcpy(sout, so, sc < *soutlen ? sc : *soutlen);
	if (soutlen != NULL)
		*soutlen = sc;
	if (nout != NULL)
		*nout = oc;
	return (kr);
}

/* a guest's method 0x10a (a compute pipeline), which waits for the host */
struct waiter {
	mach_port_t	guest;
	kern_return_t	kr;
	volatile int	done;
};

static void *
call_10a(void *arg)
{
	struct waiter *w = arg;
	uint8_t op[56];

	memset(op, 0, sizeof(op));
	*(uint32_t *)(op + 16) = 6;
	w->kr = call(w->guest, 0x10a, NULL, 0, op, sizeof(op), NULL, NULL,
	    NULL, NULL);
	w->done = 1;
	return (NULL);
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

static io_object_t
service(mach_port_t main_port, const char *cls)
{
	char m[256];
	io_object_t o = MACH_PORT_NULL;

	io_service_get_matching_service_bin(main_port, m,
	    match1(m, "IOProviderClass", cls), &o);
	return (o);
}

static mach_port_t
open_conn(io_object_t svc, uint32_t type, kern_return_t *resultp)
{
	NDR_record_t ndr = NDR_record;
	mach_port_t conn = MACH_PORT_NULL;
	kern_return_t result = -1;

	if (io_service_open_extended(svc, mach_task_self(), type, ndr, NULL, 0,
	    &result, &conn) != KERN_SUCCESS)
		result = -1;
	*resultp = result;
	return (result == 0 ? conn : MACH_PORT_NULL);
}

int
main(void)
{
	mach_port_t main_port, guest, host, host2, np;
	io_object_t gpu, hsvc;
	uint8_t sub[48], rec[4096], blk[16];
	uint64_t in[2], out[2], cq, gid, seq, size;
	uint32_t nout, soutlen, nq, stamp;
	volatile uint32_t *dq;
	mach_vm_address_t addr = 0;
	mach_vm_size_t msize = 0;
	kern_return_t kr, result;
	struct {
		mach_msg_header_t h;
		char pad[64];
	} msg;

	setvbuf(stdout, NULL, _IONBF, 0);
	if (getuid() != 0) {
		printf("pvgputest: run as root\n");
		return (1);
	}
	host_get_io_master(mach_host_self(), &main_port);
	gpu = service(main_port, "AppleParavirtGPU");
	hsvc = service(main_port, "AppleParavirtGPUHost");
	expect(gpu != MACH_PORT_NULL && hsvc != MACH_PORT_NULL,
	    "AppleParavirtGPU and AppleParavirtGPUHost");

	host = open_conn(hsvc, 0, &result);
	expect(host != MACH_PORT_NULL, "the host's user client opens");
	host2 = open_conn(hsvc, 0, &result);
	expect(host2 == MACH_PORT_NULL && result == (kern_return_t)0xe00002c5,
	    "a second host: kIOReturnExclusiveAccess");

	/* the guest: a command queue, its notification queue, a port */
	guest = open_conn(gpu, 5, &result);
	soutlen = 16;
	memset(rec, 0, sizeof(rec));
	kr = call(guest, 7, NULL, 0, rec, 64, NULL, NULL, blk, &soutlen);
	cq = *(uint64_t *)blk;
	in[0] = 256;
	in[1] = 40;
	soutlen = 16;
	kr |= call(guest, 16, in, 2, NULL, 0, NULL, NULL, blk, &soutlen);
	dq = (volatile uint32_t *)*(uint64_t *)blk;
	nq = *(uint32_t *)(blk + 8);
	in[0] = cq;
	in[1] = nq;
	kr |= call(guest, 28, in, 2, NULL, 0, NULL, NULL, NULL, NULL);
	mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &np);
	mach_port_insert_right(mach_task_self(), np, np,
	    MACH_MSG_TYPE_MAKE_SEND);
	kr |= io_connect_set_notification_port(guest, 0, np, nq);
	expect(guest != MACH_PORT_NULL && kr == KERN_SUCCESS,
	    "a guest: command queue, notification queue, port");

	/* method 0, the device's config: working set, memory, largest buffer */
	{
		uint8_t cfg[64];
		uint64_t ws, mem, maxres;

		soutlen = sizeof(cfg);
		kr = call(guest, 0, NULL, 0, NULL, 0, NULL, NULL, cfg, &soutlen);
		ws = *(uint64_t *)(cfg + 16);
		mem = *(uint64_t *)(cfg + 32);
		maxres = *(uint64_t *)(cfg + 40);
		expect(kr == KERN_SUCCESS && soutlen == 64 && mem >= (1ULL << 30) &&
		    ws == mem / 4 * 3 && maxres == mem / 2,
		    "method 0: working set 3/4 of memory, largest buffer 1/2");
	}

	/* with a host, a submission waits for it */
	memset(sub, 0, sizeof(sub));
	*(uint32_t *)sub = 4;
	*(uint64_t *)(sub + 0x10) = 0xaaaa;
	*(uint64_t *)(sub + 0x18) = 0xbbbb;
	kr = connect_trap4(guest, 0, cq, sizeof(sub), (uint64_t)sub,
	    (uint64_t)&stamp);
	expect(kr == KERN_SUCCESS && dq[2] == 0 && mach_msg(&msg.h,
	    MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(msg), np, 100,
	    MACH_PORT_NULL) == MACH_RCV_TIMED_OUT,
	    "submitted with a host: nothing completes yet");
	in[0] = 500;
	soutlen = sizeof(rec);
	kr = call(host, 0, in, 1, NULL, 0, NULL, NULL, rec, &soutlen);
	seq = *(uint64_t *)rec;
	gid = *(uint32_t *)(rec + 8);
	expect(kr == KERN_SUCCESS && soutlen == 32 + 48 && seq != 0 &&
	    gid != 0 && *(uint32_t *)(rec + 12) == (uint32_t)getpid() &&
	    *(uint32_t *)(rec + 16) == 1 &&
	    *(uint32_t *)(rec + 20) == cq && *(uint32_t *)(rec + 24) == nq &&
	    *(uint32_t *)(rec + 28) == 48 &&
	    memcmp(rec + 32, sub, sizeof(sub)) == 0,
	    "host method 0: the submission (guest, pid, kind 1, queues, "
	    "arguments)");
	in[0] = 50;
	soutlen = sizeof(rec);
	expect(call(host, 0, in, 1, NULL, 0, NULL, NULL, rec, &soutlen) ==
	    (kern_return_t)0xe00002d6, "and then none: kIOReturnTimeout");

	/* the host maps the guest's notification queue */
	in[0] = gid;
	in[1] = nq;
	nout = 1;
	kr = call(host, 2, in, 2, NULL, 0, out, &nout, NULL, NULL);
	size = out[0];
	if (kr == KERN_SUCCESS)
		kr = io_connect_map_memory_into_task(host, 0, mach_task_self(),
		    &addr, &msize, 1 /* kIOMapAnywhere */);
	expect(kr == KERN_SUCCESS && size >= 4096 && msize == size &&
	    *(volatile uint32_t *)addr == dq[0],
	    "host method 2 and IOConnectMapMemory: the guest's queue, shared");

	/* the driver's object methods reach the host, in order */
	{
		uint8_t op[40];
		uint64_t o = 0;
		uint32_t no = 1;

		memset(op, 0x5a, sizeof(op));
		op[0] = 0x42;
		kr = call(guest, 0x101, NULL, 0, op, sizeof(op), &o, &no, NULL,
		    NULL);
		in[0] = 500;
		soutlen = sizeof(rec);
		expect(kr == KERN_SUCCESS && call(host, 0, in, 1, NULL, 0,
		    NULL, NULL, rec, &soutlen) == KERN_SUCCESS &&
		    soutlen == 32 + 40 && *(uint32_t *)(rec + 16) == 2 &&
		    *(uint32_t *)(rec + 20) == 0x101 &&
		    *(uint32_t *)(rec + 8) == gid &&
		    memcmp(rec + 32, op, sizeof(op)) == 0,
		    "method 0x101: answered at once, its input to the host "
		    "(kind 2)");
	}

	/* a guest buffer (method 9), shared with the host (method 3) */
	{
		uint8_t args[160], ro[88];
		volatile uint32_t *buf;
		mach_vm_address_t baddr = 0;
		mach_vm_size_t bsize = 0;
		uint32_t rid;

		memset(args, 0, sizeof(args));
		*(uint64_t *)(args + 72) = 8192;
		soutlen = sizeof(ro);
		kr = call(guest, 9, NULL, 0, args, sizeof(args), NULL, NULL,
		    ro, &soutlen);
		buf = (volatile uint32_t *)*(uint64_t *)(ro + 8);
		rid = *(uint32_t *)(ro + 36);
		if (kr == KERN_SUCCESS)
			buf[0] = 0x12345678, buf[2047] = 0x9abcdef0;
		in[0] = gid;
		in[1] = rid;
		nout = 1;
		if (kr == KERN_SUCCESS)
			kr = call(host, 3, in, 2, NULL, 0, out, &nout, NULL,
			    NULL);
		if (kr == KERN_SUCCESS)
			kr = io_connect_map_memory_into_task(host, 0,
			    mach_task_self(), &baddr, &bsize, 1);
		/* 8K asked: one 16K block, for the host's GPU */
		expect(kr == KERN_SUCCESS && out[0] == 16384 &&
		    bsize == 16384 && (baddr & 0x3fff) == 0 &&
		    ((volatile uint32_t *)baddr)[0] == 0x12345678 &&
		    ((volatile uint32_t *)baddr)[2047] == 0x9abcdef0,
		    "host method 3: a guest buffer (a 16K block, mapped 16K-"
		    "aligned), with the guest's writes");
		if (kr == KERN_SUCCESS)
			((volatile uint32_t *)baddr)[1] = 0x55aa55aa;
		expect(kr == KERN_SUCCESS && buf[1] == 0x55aa55aa,
		    "and the host's writes show in the guest's mapping");
	}

	/* an IOSurface (IOSurfaceRoot method 0), shared with the host (4) */
	{
		static const char *const keys[] = { "IOSurfaceWidth",
		    "IOSurfaceHeight", "IOSurfaceBytesPerElement",
		    "IOSurfacePixelFormat" };
		static const uint32_t vals[] = { 64, 32, 4, 0x42475241 };
		mach_port_t ios;
		mach_vm_address_t saddr = 0;
		mach_vm_size_t ssize = 0;
		uint64_t sout[5] = { 0 }, sin1 = 0, base;
		uint32_t sid, n = 5, slen = 3176;
		static uint8_t so[3176];
		char sd[512];

		ios = open_conn(service(main_port, "IOSurfaceRoot"), 0,
		    &result);
		kr = call(ios, 0, &sin1, 1, sd, numdict(sd, keys, vals, 4),
		    NULL, NULL, so, &slen);
		base = *(uint64_t *)so;
		sid = *(uint32_t *)(so + 24);
		if (kr == KERN_SUCCESS && base != 0)
			((volatile uint32_t *)base)[64 * 31 + 5] = 0xc0ffee;
		in[0] = sid;
		kr = call(host, 4, in, 1, NULL, 0, sout, &n, NULL, NULL);
		expect(kr == KERN_SUCCESS && n == 5 && sout[0] >= 256 * 32 &&
		    sout[1] == 64 && sout[2] == 32 && sout[3] == 256 &&
		    sout[4] == 0x42475241,
		    "host method 4: an IOSurface by ID, its size and shape");
		kr = io_connect_map_memory_into_task(host, 0, mach_task_self(),
		    &saddr, &ssize, 1);
		if (kr == KERN_SUCCESS)
			((volatile uint32_t *)saddr)[1] = 0xbeef;
		expect(kr == KERN_SUCCESS && ((volatile uint32_t *)saddr)
		    [64 * 31 + 5] == 0xc0ffee &&
		    ((volatile uint32_t *)base)[1] == 0xbeef,
		    "its pixels are the guest's, both ways");
		expect(kr == KERN_SUCCESS && (saddr & 0x3fff) == 0 &&
		    (base & 0x3fff) == 0 && ssize >= 16384,
		    "both mappings 16K-aligned, 16K blocks (what agxdrm's "
		    "GEM_USERPTR takes)");
		in[0] = 0x7fffffff;
		n = 5;
		expect(call(host, 4, in, 1, NULL, 0, sout, &n, NULL, NULL) ==
		    (kern_return_t)0xe00002f0,
		    "no such surface: kIOReturnNotFound");
		io_service_close(ios);
	}

	/* completed with status 7 */
	in[0] = seq;
	in[1] = 7;
	kr = call(host, 1, in, 2, NULL, 0, NULL, NULL, NULL, NULL);
	expect(kr == KERN_SUCCESS && mach_msg(&msg.h, MACH_RCV_MSG |
	    MACH_RCV_TIMEOUT, 0, sizeof(msg), np, 1000, MACH_PORT_NULL) ==
	    KERN_SUCCESS && dq[2] == 88 && *(uint64_t *)(dq + 4) == 0xaaaa &&
	    dq[10] == 7 && *(uint64_t *)(dq + 15) == 0xbbbb && dq[21] == 7 &&
	    *(volatile uint32_t *)(addr + 8) == 88,
	    "host method 1: the guest's blocks posted, status 7, port woken");
	expect(call(host, 1, in, 2, NULL, 0, NULL, NULL, NULL, NULL) ==
	    (kern_return_t)0xe00002f0, "completed twice: kIOReturnNotFound");

	/* method 0x10a: its caller waits until the host answers it */
	{
		struct waiter w = { guest, 0, 0 };
		pthread_t t;
		uint64_t mseq;

		pthread_create(&t, NULL, call_10a, &w);
		/* past what earlier cases left queued (a resource's 9) */
		for (int i = 0; i < 8; i++) {
			in[0] = 1000;
			soutlen = sizeof(rec);
			kr = call(host, 0, in, 1, NULL, 0, NULL, NULL, rec,
			    &soutlen);
			if (kr != KERN_SUCCESS || *(uint32_t *)(rec + 20) == 0x10a)
				break;
		}
		mseq = *(uint64_t *)rec;
		usleep(200000);
		expect(kr == KERN_SUCCESS && *(uint32_t *)(rec + 16) == 2 &&
		    *(uint32_t *)(rec + 20) == 0x10a &&
		    *(uint32_t *)(rec + 24) == 1 && !w.done,
		    "method 0x10a reaches the host to be answered (nq 1), its "
		    "caller still waiting");
		in[0] = mseq;
		in[1] = 0;
		kr = call(host, 1, in, 2, NULL, 0, NULL, NULL, NULL, NULL);
		pthread_join(t, NULL);
		expect(kr == KERN_SUCCESS && w.done && w.kr == KERN_SUCCESS,
		    "host method 1 answers it: the call returns");

		/* the host goes while one waits: the caller goes on */
		w.done = 0;
		pthread_create(&t, NULL, call_10a, &w);
		in[0] = 1000;
		soutlen = sizeof(rec);
		(void)call(host, 0, in, 1, NULL, 0, NULL, NULL, rec, &soutlen);
		io_service_close(host);
		mach_port_deallocate(mach_task_self(), host);
		pthread_join(t, NULL);
		expect(w.done && w.kr == KERN_SUCCESS,
		    "the host closes while a 0x10a waits: the call returns");
		host = open_conn(hsvc, 0, &result);
		expect(host != MACH_PORT_NULL, "and the host opens again");
	}

	/* a host that goes completes what it left, status 0 */
	dq[1] = dq[2];		/* the reader took them */
	kr = connect_trap4(guest, 0, cq, sizeof(sub), (uint64_t)sub,
	    (uint64_t)&stamp);
	io_service_close(host);
	mach_port_deallocate(mach_task_self(), host);
	expect(kr == KERN_SUCCESS && mach_msg(&msg.h, MACH_RCV_MSG |
	    MACH_RCV_TIMEOUT, 0, sizeof(msg), np, 1000, MACH_PORT_NULL) ==
	    KERN_SUCCESS && dq[2] == 176 && dq[32] == 0,
	    "the host closes: its pending submission completes, status 0");
	host = open_conn(hsvc, 0, &result);
	expect(host != MACH_PORT_NULL, "and a host can open again");
	if (host != MACH_PORT_NULL)
		io_service_close(host);
	io_service_close(guest);
	printf("pvgputest: %d/%d passed\n", passed, passed + failed);
	return (failed != 0);
}
