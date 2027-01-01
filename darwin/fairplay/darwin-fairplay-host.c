/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * darwin-fairplay-host: runs Apple's FairPlayIOKit driver, unchanged, for
 * macOS's identity service (adid) in the Apple root.  Without it the Mac's
 * identity with Apple can't be set up, and iCloud stays signed out.
 *
 *	darwin-fairplay-host DIR		serve darwin.ko's calls
 *	darwin-fairplay-host -t DIR		try the driver, without macOS
 *	darwin-fairplay-host -x KERNEL DIR	take it out of a macOS kernel
 *
 * The driver isn't part of this: it comes from the Mac's own macOS
 * (-x, extract.c), and DIR (/var/db/darwin-fairplay) holds it.
 *
 * It is placed in this ordinary process as a kernel would place it, and
 * every kernel function it calls is one of those below, or ends the program
 * with the function's name.  It gets no hardware, files, network or root
 * (confine): only the calls /dev/darwin_fairplay brings, and the memory of
 * their callers that the calls name (darwin_fairplay.h).  What it looks for
 * and isn't here (the AES engine, for one) it is told isn't there.  The log
 * has the first few calls of each function, with addresses, no contents.
 */
#include <sys/types.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <sys/param.h>
#include <sys/capsicum.h>
#include <sys/ioctl.h>

#include <compat/darwin/darwin_fairplay.h>

#include <err.h>
#include <errno.h>
#include <pwd.h>
#include <time.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ucontext.h>
#include <unistd.h>

#include "extract.h"

typedef uint64_t u64;
/* a: the registers x0-x8 at the call; sp: the arguments on the stack */
typedef u64 (*impl_t)(u64 *a, u64 *sp);

struct ext { char *name; impl_t fn; void *data; unsigned calls; };
struct sym { u64 va; char *name; };

static struct ext exts[1024];
static struct sym syms[1024];
static int nexts, nsyms;
static u64 lo = ~0ULL, hi, slide;
static uint32_t *tramps;
static const char *stage = "loading";

#define	TRAMP_WORDS	8

static const char *
where(u64 pc)
{
	static char buf[2][256];
	static int n;
	char *b = buf[n ^= 1];
	struct sym *s = NULL;
	u64 va = pc - slide;

	if (pc >= (u64)tramps && pc < (u64)(tramps + TRAMP_WORDS * nexts)) {
		snprintf(b, 256, "kernel's %s", exts[(pc - (u64)tramps) /
		    (4 * TRAMP_WORDS)].name);
		return (b);
	}
	if (va < lo || va >= hi) {
		snprintf(b, 256, "%#lx, outside the driver", pc);
		return (b);
	}
	for (int i = 0; i < nsyms; i++)
		if (syms[i].va <= va)
			s = &syms[i];
	snprintf(b, 256, "%s+%#lx", s ? s->name : "?", va - (s ? s->va : 0));
	return (b);
}

static void
crash(int sig, siginfo_t *si, void *v)
{
	struct gpregs *g = &((ucontext_t *)v)->uc_mcontext.mc_gpregs;

	printf("STOPPED while %s: signal %d at %s (%#lx), address %p\n",
	    stage, sig, where(g->gp_elr), g->gp_elr - slide, si->si_addr);
	if (g->gp_elr - slide >= lo && g->gp_elr - slide < hi)
		printf("  instruction %08x\n", *(uint32_t *)g->gp_elr);
	printf("  called from %s\n", where(g->gp_lr & 0xffffffffffffULL));
	for (int i = 0; i < 30; i += 6)
		printf("  x%-2d %lx %lx %lx %lx %lx %lx\n", i, g->gp_x[i],
		    g->gp_x[i + 1], g->gp_x[i + 2], g->gp_x[i + 3],
		    g->gp_x[i + 4], g->gp_x[i + 5]);
	fflush(stdout);
	_exit(3);
}

/* Apple's variable arguments: one 8-byte slot each, in memory. */
static int
fmt(char *out, size_t n, const char *f, u64 *va)
{
	char spec[32];
	size_t o = 0, k;
	int r;

#define	LEFT	(o < n ? n - o : 0)
#define	AT	(o < n ? out + o : NULL)
	while (*f != '\0') {
		if (*f != '%') {
			if (o < n)
				out[o] = *f;
			o++, f++;
			continue;
		}
		for (k = 0, r = 0; *f != '\0' && k < sizeof(spec) - 1;) {
			spec[k++] = *f++;
			if (k > 1 && strchr("diouxXcsp%n", spec[k - 1]))
				break;
		}
		spec[k] = '\0';
		if (strchr(spec, '*') != NULL || spec[k - 1] == 'n')
			r = snprintf(AT, LEFT, "<%s>", spec + 1);
		else if (spec[k - 1] == '%')
			r = snprintf(AT, LEFT, "%%");
		else if (spec[k - 1] == 's') {
			const char *s = (const char *)*va++;
			r = snprintf(AT, LEFT, spec, s ? s : "(null)");
		} else if (strchr(spec, 'l') || strchr(spec, 'q') ||
		    strchr(spec, 'z') || spec[k - 1] == 'p')
			r = snprintf(AT, LEFT, spec, *va++);
		else
			r = snprintf(AT, LEFT, spec, (int)*va++);
		o += r > 0 ? r : 0;
	}
	if (n > 0)
		out[o < n ? o : n - 1] = '\0';
	return ((int)o);
}

/* ---- the kernel's functions ---- */
#define	F(n)	static u64 n(u64 *a __unused, u64 *sp __unused)

F(f_zero) { return (0); }
F(f_one) { return (1); }
F(f_self) { return (a[0]); }
F(f_iolog)
{
	char b[1024];

	fmt(b, sizeof(b), (char *)a[0], sp);
	printf("    IOLog: %s%s", b, strchr(b, '\n') ? "" : "\n");
	return (0);
}
F(f_iologv)
{
	char b[1024];

	fmt(b, sizeof(b), (char *)a[0], (u64 *)a[1]);
	printf("    IOLogv: %s%s", b, strchr(b, '\n') ? "" : "\n");
	return (0);
}
F(f_vsnprintf)
{
	return (fmt((char *)a[0], a[1], (char *)a[2], (u64 *)a[3]));
}
/* OSMetaClass(name, super, size) */
F(f_metaclass)
{
	printf("    class %s, %u bytes\n", (char *)a[1], (unsigned)a[3]);
	return (a[0]);
}
/* (kalloc_type_view, size) */
F(f_new) { return ((u64)calloc(1, a[1] + 64)); }
/* (kalloc_type_view): its size is at 44 (xnu kern/kalloc.h) */
F(f_type_new)
{
	uint32_t size = *(uint32_t *)(a[0] + 44);

	if (size == 0 || size > 1 << 20) {
		printf("    a size of %u?\n", size);
		exit(4);
	}
	return ((u64)calloc(1, size + 64));
}
F(f_aligned)	/* (size, alignment) */
{
	void *p = NULL;

	if (posix_memalign(&p, a[1] < 16 ? 16 : a[1], a[0] + 64) != 0)
		return (0);
	return ((u64)memset(p, 0, a[0]));
}
/* (interval, scale, &deadline): in ns */
F(f_deadline)
{
	struct timespec ts;

	clock_gettime(CLOCK_UPTIME, &ts);
	*(u64 *)a[2] = ts.tv_sec * 1000000000ULL + ts.tv_nsec +
	    (u64)(uint32_t)a[0] * (uint32_t)a[1];
	return (0);
}
/* (struct timeval *) */
F(f_uptime)
{
	struct timespec ts;

	clock_gettime(CLOCK_UPTIME, &ts);
	((u64 *)a[0])[0] = ts.tv_sec;
	((uint32_t *)a[0])[2] = ts.tv_nsec / 1000;
	return (0);
}
F(f_malloc) { return ((u64)calloc(1, a[0] + 64)); }
F(f_lock_new)
{
	pthread_mutexattr_t at;
	pthread_mutex_t *m = calloc(1, sizeof(*m));

	pthread_mutexattr_init(&at);
	pthread_mutexattr_settype(&at, PTHREAD_MUTEX_ERRORCHECK);
	pthread_mutex_init(m, &at);
	return ((u64)m);
}
F(f_lock)
{
	if (pthread_mutex_lock((pthread_mutex_t *)a[0]) != 0)
		printf("    (a lock taken twice)\n");
	return (0);
}
F(f_unlock)
{
	if (pthread_mutex_unlock((pthread_mutex_t *)a[0]) != 0)
		printf("    (a lock released that wasn't held)\n");
	return (0);
}
F(f_memcpy) { return ((u64)memcpy((void *)a[0], (void *)a[1], a[2])); }
F(f_memset) { return ((u64)memset((void *)a[0], (int)a[1], a[2])); }
F(f_strlcpy) { return (strlcpy((char *)a[0], (char *)a[1], a[2])); }
F(f_random) { arc4random_buf((void *)a[0], (uint32_t)a[1]); return (0); }
F(f_microtime)
{
	struct timeval tv;

	gettimeofday(&tv, NULL);
	*(u64 *)a[0] = tv.tv_sec;
	*(uint32_t *)a[1] = tv.tv_usec;
	return (0);
}
F(f_chkfail) { printf("    stack check failed\n"); exit(4); }
/* (map, &address, size, ...) */
F(f_kmem_alloc)
{
	void *p = mmap(NULL, a[2], PROT_READ | PROT_WRITE,
	    MAP_ANON | MAP_PRIVATE, -1, 0);

	if (p == MAP_FAILED)
		return (3);
	*(u64 *)a[1] = (u64)p;
	return (0);
}
F(f_kmem_free) { munmap((void *)a[1], a[2]); return (0); }
/* only said, never run: the driver's own later work */
F(f_call_new) { return ((u64)calloc(1, 256)); }
F(f_thread)
{
	printf("    wants a thread at %s\n", where(a[0] & 0xffffffffffffULL));
	return (5);
}
F(f_vnode_open)
{
	printf("    wants the file %s, flags %#x\n", (char *)a[0], (int)a[1]);
	return (2);
}
F(f_sysctl)
{
	/* (name, old, &oldlen, new, newlen) */
	size_t *len = (size_t *)a[2];

	printf("    wants sysctl %s (%zu bytes of room)\n", (char *)a[0],
	    len ? *len : 0);
	/* seconds of the Mac's clock that is never set back (the RTC) */
	if (strcmp((char *)a[0], "kern.monotonicclock") == 0 && a[1] != 0 &&
	    len != NULL && *len == 4) {
		*(uint32_t *)a[1] = (uint32_t)time(NULL);
		return (0);
	}
	printf("    (not a name known here)\n");
	return (2);
}
/* a matching dictionary is its class name here */
F(f_matching)
{
	printf("    looks for the service %s\n", (char *)a[0]);
	return (a[0]);
}

/* ---- a caller's memory, as IOMemoryDescriptor and IOMemoryMap ---- */
static u64 sign(u64, u64, int, unsigned, int, int);
#define	LOCAL	(~0ULL)		/* the self-test's "task" */
static int dev = -1;		/* /dev/darwin_fairplay */
static u64 seq;			/* the request being served */
static int entitled;

/* vt: first in each, as in a C++ object */
struct md {
	u64 vt, addr, len;
	uint32_t opt;
	u64 task;		/* 0: this process */
	char *buf;		/* a buffer descriptor's own memory */
	int refs;
};
struct map { u64 vt; struct md *md; char *at; uint32_t opt; };
static u64 md_vt[128], map_vt[64], bool_vt[16];
static struct { u64 vt; } bool_true;
static void *bool_ptr = &bool_true;

static void
set_vt(void *obj, u64 *vt)
{
	*(u64 *)obj = sign((u64)vt, (u64)obj, 1, 0xcda1, 1, 2);
}

/* size bytes between a caller and here; 0, or an IOReturn */
static uint32_t
memory(struct md *m, u64 off, void *buf, u64 size, int write)
{
	struct fph_memory fm = { .seq = seq, .addr = m->addr + off,
	    .buf = (u64)buf, .size = (uint32_t)size, .write = write };

	if (off > m->len || size > m->len - off)
		return (0xe00002c2);
	if (size == 0)
		return (0);
	if (m->buf != NULL || m->task == 0 || m->task == LOCAL) {
		char *p = m->buf ? m->buf + off : (char *)(m->addr + off);
		memcpy(write ? p : buf, write ? buf : p, size);
		return (0);
	}
	if (ioctl(dev, FPH_IOC_MEMORY, &fm) != 0) {
		printf("    caller's memory: %s\n", strerror(errno));
		return (0xe00002bc);
	}
	return (0);
}

/* IOMemoryDescriptor::withAddressRange(addr, len, options, task) */
F(f_md)
{
	struct md *m;

	if (a[1] == 0 || a[1] > FPH_MEMORY_MAX)
		return (0);
	m = calloc(1, sizeof(*m));
	set_vt(m, md_vt);
	m->addr = a[0], m->len = a[1], m->opt = a[2], m->task = a[3];
	m->refs = 1;
	printf("    %lu bytes of %s, options %#x\n", m->len, m->task ?
	    "the caller" : "ours", m->opt);
	return ((u64)m);
}
/* IOBufferMemoryDescriptor::inTaskWithOptions(task, opt, size, align) */
F(f_bmd)
{
	struct md *m;

	if (a[2] == 0 || a[2] > FPH_MEMORY_MAX)
		return (0);
	m = calloc(1, sizeof(*m));
	set_vt(m, md_vt);
	m->len = a[2], m->opt = a[1];
	m->buf = aligned_alloc(16384, roundup2(a[2], 16384));
	memset(m->buf, 0, a[2]);
	m->refs = 1;
	return ((u64)m);
}
F(md_release)
{
	struct md *m = (struct md *)a[0];

	if (--m->refs == 0) {
		if (m->buf != NULL) {
			explicit_bzero(m->buf, m->len);
			free(m->buf);
		}
		free(m);
	}
	return (0);
}
F(md_direction) { return (((struct md *)a[0])->opt & 3); }
F(md_bytes) { return ((u64)((struct md *)a[0])->buf); }
F(md_read)	/* (offset, bytes, length) */
{
	return (memory((struct md *)a[0], a[1], (void *)a[2], a[3], 0) == 0 ?
	    a[3] : 0);
}
F(md_write)
{
	return (memory((struct md *)a[0], a[1], (void *)a[2], a[3], 1) == 0 ?
	    a[3] : 0);
}
F(md_map)	/* (options) */
{
	struct md *m = (struct md *)a[0];
	struct map *p = calloc(1, sizeof(*p));

	p->at = calloc(1, m->len + 16);
	if (memory(m, 0, p->at, m->len, 0) != 0) {
		free(p->at);
		free(p);
		return (0);
	}
	set_vt(p, map_vt);
	p->md = m, p->opt = a[1];
	m->refs++;
	return ((u64)p);
}
F(map_release)	/* (kIOMapReadOnly 0x1000; direction 1: to the caller) */
{
	struct map *p = (struct map *)a[0];
	u64 r[1] = { (u64)p->md };

	if ((p->opt & 0x1000) == 0 && (p->md->opt & 1) != 0)
		(void)memory(p->md, 0, p->at, p->md->len, 1);
	explicit_bzero(p->at, p->md->len);
	free(p->at);
	free(p);
	return (md_release(r, NULL));
}
F(map_address) { return ((u64)((struct map *)a[0])->at); }
F(map_length) { return (((struct map *)a[0])->md->len); }

/* IOUserClient::copyClientEntitlement(task, key) */
F(f_entitlement)
{
	int yes = entitled && strcmp((char *)a[1],
	    "com.apple.private.FairPlayIOKitUserClient.access") == 0;

	printf("    entitlement %s: %s\n", (char *)a[1], yes ? "yes" : "no");
	return (yes ? (u64)&bool_true : 0);
}
/* xnu's random(): 31 bits */
F(f_random31) { return (arc4random() & 0x7fffffff); }
/* IORegistryEntry::fromPath(path, ...): only said, and not found */
F(f_from_path)
{
	printf("    wants the registry entry %s\n", (char *)a[0]);
	return (0);
}
F(f_strlen) { return (strlen((char *)a[0])); }
F(f_memmove) { return ((u64)memmove((void *)a[0], (void *)a[1], a[2])); }

/*
 * The virtual functions of the objects made here.  Their places in the
 * tables, and the signatures the driver calls them with, are this kernel's:
 * the V lines of driver.txt, by class and function.
 */
#define	BOOL	"__ZTV9OSBoolean"
#define	MAP	"__ZTV11IOMemoryMap"
#define	MD	"__ZTV18IOMemoryDescriptor"
#define	GMD	"__ZTV25IOGeneralMemoryDescriptor"
#define	BMD	"__ZTV24IOBufferMemoryDescriptor"
#define	RELEASE	"__ZNK8OSObject7releaseEv"
static const struct {
	u64 *vt;
	size_t size;
	const char *class, *fname, *name;
	impl_t fn;
} objs[] = {
#define	V(vt)	vt, sizeof(vt)
	{ V(bool_vt), BOOL, RELEASE, "OSBoolean release", f_zero },
	{ V(md_vt), MD, RELEASE, "descriptor release", md_release },
	{ V(md_vt), MD, "__ZNK18IOMemoryDescriptor12getDirectionEv",
	    "descriptor getDirection", md_direction },
	{ V(md_vt), MD, "__ZN18IOMemoryDescriptor9readBytesEyPvy",
	    "descriptor readBytes", md_read },
	{ V(md_vt), MD, "__ZN18IOMemoryDescriptor10writeBytesEyPKvy",
	    "descriptor writeBytes", md_write },
	{ V(md_vt), GMD, "__ZN25IOGeneralMemoryDescriptor7prepareEj",
	    "descriptor prepare", f_zero },
	{ V(md_vt), GMD, "__ZN25IOGeneralMemoryDescriptor8completeEj",
	    "descriptor complete", f_zero },
	{ V(md_vt), MD, "__ZN18IOMemoryDescriptor3mapEj",
	    "descriptor map", md_map },
	{ V(md_vt), BMD, "__ZN24IOBufferMemoryDescriptor14getBytesNoCopyEv",
	    "descriptor getBytesNoCopy", md_bytes },
	{ V(map_vt), MAP, RELEASE, "map release", map_release },
	{ V(map_vt), MAP, "__ZN11IOMemoryMap17getVirtualAddressEv",
	    "map getVirtualAddress", map_address },
	{ V(map_vt), MAP, "__ZN11IOMemoryMap9getLengthEv",
	    "map getLength", map_length },
#undef V
};

/* Where class has its virtual function fname, and its signature. */
static void
slot_of(FILE *f, const char *class, const char *fname, u64 *slot,
    unsigned *div)
{
	char line[1024], c[256], name[768];

	rewind(f);
	while (fgets(line, sizeof(line), f) != NULL)
		if (sscanf(line, "V %255s %lx %x %767s", c, slot, div,
		    name) == 4 && strcmp(c, class) == 0 &&
		    strcmp(name, fname) == 0)
			return;
	errx(1, "this macOS's %s has no %s", class, fname);
}

#define	UC	"__ZN40com_apple_driver_FairPlayIOKitUserClient"
static const struct { const char *name; impl_t fn; } impls[] = {
	/* (view, size), zeroed; (view, address, size) */
	{ "_IOMallocTypeVarImpl", f_new }, { "_IOFreeTypeVarImpl", f_zero },
	{ "_strlen", f_strlen }, { "_random", f_random31 },
	{ "_kmem_alloc_external", f_kmem_alloc },
	{ "_kmem_free_external", f_kmem_free },
	{ "__ZN15IORegistryEntry8fromPathEPKcPK15IORegistryPlanePcPiPS_",
	    f_from_path },
	{ "_memmove", f_memmove }, { "_memcpy_chk", f_memcpy },
	{ "__ZN18IOMemoryDescriptor16withAddressRangeEyyjP4task", f_md },
	{ "__ZN24IOBufferMemoryDescriptor17inTaskWithOptionsEP4taskjmm",
	    f_bmd },
	{ "__ZN12IOUserClient21copyClientEntitlementEP4taskPKc",
	    f_entitlement },
	{ "__ZN15OSMetaClassBase12safeMetaCastEPKS_PK11OSMetaClass",
	    f_self },
	{ "super " UC "12initWithTaskEP4taskPvj", f_one },
	{ "super " UC "5startEP9IOService", f_one },
	{ "super " UC "4stopEP9IOService", f_zero },
	{ "super " UC "11clientCloseEv", f_zero },
	/* all that clientClose does; the client's object isn't freed */
	{ "__ZN9IOService9terminateEj", f_one },
	{ "super " UC "10clientDiedEv", f_zero },
	{ "super __ZN18FPMemoryDescriptor4freeEv", f_zero },
	{ "__ZN8OSObject4initEv", f_one },
	{ "__ZN8OSObject4freeEv", f_zero },
	{ "_IOLog", f_iolog }, { "_IOLogv", f_iologv },
	{ "_vsnprintf", f_vsnprintf },
	{ "__ZN11OSMetaClassC2EPKcPKS_j", f_metaclass },
	{ "__ZN11OSMetaClassD2Ev", f_zero },
	{ "__ZNK11OSMetaClass19instanceConstructedEv", f_zero },
	{ "_OSObject_typed_operator_new", f_new },
	{ "_OSObject_typed_operator_delete", f_zero },
	{ "__ZN8OSObjectC2EPK11OSMetaClass", f_self },
	{ "__ZN8OSObjectD2Ev", f_zero },
	{ "__ZN9IOServiceC2EPK11OSMetaClass", f_self },
	{ "__ZN9IOServiceD2Ev", f_zero },
	{ "super __ZN30com_apple_driver_FairPlayIOKit4initEP12OSDictionary",
	    f_one },
	{ "super __ZN30com_apple_driver_FairPlayIOKit5probeEP9IOServicePi",
	    f_self },
	{ "super __ZN30com_apple_driver_FairPlayIOKit5startEP9IOService",
	    f_one },
	{ "super __ZN30com_apple_driver_FairPlayIOKit4stopEP9IOService",
	    f_zero },
	{ "super __ZN30com_apple_driver_FairPlayIOKit4freeEv", f_zero },
	{ "__ZN9IOService4initEP12OSDictionary", f_one },
	{ "__ZN9IOService5probeEPS_Pi", f_self },
	{ "__ZN9IOService5startEPS_", f_one },
	{ "__ZN9IOService15registerServiceEj", f_zero },
	{ "__ZN9IOService4stopEPS_", f_zero },
	{ "__ZN9IOService4freeEv", f_zero },
	{ "__ZN12IOUserClientC2EPK11OSMetaClass", f_self },
	{ "__ZN12IOUserClientD2Ev", f_zero },
	{ "__ZN9IOService15serviceMatchingEPKcP12OSDictionary", f_matching },
	{ "__ZN9IOService14waitForServiceEP12OSDictionaryP13mach_timespec",
	    f_zero },
	{ "_IOMallocTypeImpl", f_type_new }, { "_IOFreeTypeImpl", f_zero },
	{ "_IOMallocData_external", f_malloc },
	{ "_IOMallocZeroData_external", f_malloc },
	{ "_IOMalloc_external", f_malloc }, { "_IOFree", f_zero },
	{ "_IOMallocZero_external", f_malloc },
	{ "_IOMallocData", f_malloc }, { "_IOFreeData", f_zero },
	{ "_IOLockAlloc", f_lock_new }, { "_IOLockFree", f_zero },
	{ "_IOLockLock", f_lock }, { "_IOLockUnlock", f_unlock },
	{ "_IORWLockAlloc", f_lock_new }, { "_IORWLockFree", f_zero },
	{ "_IORWLockRead", f_lock }, { "_IORWLockWrite", f_lock },
	{ "_IORWLockUnlock", f_unlock },
	{ "_lck_rw_lock_exclusive", f_lock }, { "_lck_rw_lock_shared", f_lock },
	{ "_lck_rw_done", f_unlock }, { "_lck_rw_unlock_exclusive", f_unlock },
	{ "_lck_rw_unlock_shared", f_unlock }, { "_lck_rw_unlock", f_unlock },
	{ "_lck_mtx_lock", f_lock }, { "_lck_mtx_unlock", f_unlock },
	{ "_memcpy", f_memcpy }, { "_memset", f_memset },
	{ "_strlcpy", f_strlcpy }, { "_read_random", f_random },
	{ "_microuptime", f_uptime },
	{ "_IOMallocAligned_external", f_aligned },
	{ "_IOFreeAligned", f_zero }, { "_IOFreeAligned_external", f_zero },
	{ "_clock_interval_to_deadline", f_deadline },
	{ "_thread_call_enter_delayed", f_zero },
	{ "_thread_call_cancel_wait", f_zero },
	{ "_clock_get_calendar_microtime", f_microtime },
	{ "___stack_chk_fail", f_chkfail },
	{ "_kmem_alloc", f_kmem_alloc }, { "_kmem_free", f_kmem_free },
	{ "_thread_call_allocate", f_call_new },
	{ "_thread_call_free", f_one },
	{ "_kernel_thread_start", f_thread },
	{ "_vnode_open", f_vnode_open },
	{ "_kernel_sysctlbyname", f_sysctl }, { "_sysctlbyname", f_sysctl },
};

u64 fp_call(u64 idx, u64 *a, u64 *sp, u64 lr);
u64
fp_call(u64 idx, u64 *a, u64 *sp, u64 lr)
{
	struct ext *e = &exts[idx];
	u64 r;

	if (e->calls++ < 4 || e->fn == NULL) {
		printf("  %s(%lx, %lx, %lx, %lx) from %s\n", e->name, a[0],
		    a[1], a[2], a[3], where(lr & 0xffffffffffffULL));
		if (e->calls == 4)
			printf("    (more calls of it aren't shown)\n");
	}
	if (e->fn == NULL) {
		printf("NOT WRITTEN YET: %s, while %s\n", e->name, stage);
		fflush(stdout);
		_exit(2);
	}
	r = e->fn(a, sp);
	fflush(stdout);
	return (r);
}

void fp_enter(void);
__asm__(
"	.text\n	.p2align 2\n	.globl fp_enter\n"
"fp_enter:\n"
"	stp	x29, x30, [sp, #-96]!\n"
"	mov	x29, sp\n"
"	stp	x0, x1, [sp, #16]\n"
"	stp	x2, x3, [sp, #32]\n"
"	stp	x4, x5, [sp, #48]\n"
"	stp	x6, x7, [sp, #64]\n"
"	str	x8, [sp, #80]\n"
"	mov	x0, x17\n"
"	add	x1, sp, #16\n"
"	add	x2, sp, #96\n"
"	mov	x3, x30\n"
"	bl	fp_call\n"
"	ldp	x29, x30, [sp], #96\n"
"	ret\n");

static u64
sign(u64 p, u64 at, int auth, unsigned div, int addrdiv, int key)
{
	u64 d = div;

	if (!auth)
		return (p);
	if (addrdiv)
		d = div != 0 ? (at & 0xffffffffffffULL) | (u64)div << 48 : at;
	switch (key) {
	case 0: __asm__("hint #0; .arch_extension pauth; pacia %0, %1" :
		    "+r"(p) : "r"(d)); break;
	case 1: __asm__(".arch_extension pauth; pacib %0, %1" :
		    "+r"(p) : "r"(d)); break;
	case 2: __asm__(".arch_extension pauth; pacda %0, %1" :
		    "+r"(p) : "r"(d)); break;
	case 3: __asm__(".arch_extension pauth; pacdb %0, %1" :
		    "+r"(p) : "r"(d)); break;
	}
	return (p);
}

static u64
strip(u64 p)
{
	return (p & 0xffffffffffffULL);
}

static u64
own(const char *name)
{
	for (int i = 0; i < nsyms; i++)
		if (strcmp(syms[i].name, name) == 0)
			return (syms[i].va + slide);
	errx(1, "the driver has no %s", name);
}

static u64
ext_addr(const char *name)
{
	int i;

	for (i = 0; i < nexts; i++)
		if (strcmp(exts[i].name, name) == 0)
			break;
	if (i == nexts) {
		if (nexts == 1024)
			errx(1, "too many names");
		exts[nexts++].name = strdup(name);
		for (size_t k = 0; k < sizeof(impls) / sizeof(impls[0]); k++)
			if (strcmp(impls[k].name, name) == 0)
				exts[i].fn = impls[k].fn;
		/* the kernel's data: class objects, tables, constants */
		if (strstr(name, "MetaClassE") || strstr(name, "metaClassE") ||
		    strncmp(name, "__ZTV", 5) == 0 ||
		    strcmp(name, "_NDR_record") == 0 ||
		    strcmp(name, "_PAGE_SHIFT_CONST") == 0 ||
		    strcmp(name, "___stack_chk_guard") == 0 ||
		    strcmp(name, "_kOSBooleanTrue") == 0 ||
		    strcmp(name, "_kernel_task") == 0) {
			exts[i].data = calloc(1, 16384);
			if (strcmp(name, "_PAGE_SHIFT_CONST") == 0)
				*(int *)exts[i].data = 14;
		}
	}
	if (exts[i].data != NULL)
		return ((u64)exts[i].data);
	return ((u64)(tramps + TRAMP_WORDS * i));
}

/*
 * The kernel's table of virtual functions vt, from the table of the driver's
 * class made from it: the same places and signatures.  What the driver
 * overrides is called "super NAME" here.
 */
static void
super_table(FILE *f, const char *vt, const char *mine)
{
	char line[1024], name[768], sup[800];
	u64 from = own(mine) - slide, va, to, *t;
	unsigned div;
	int auth, adiv, key, n = 0;

	t = (u64 *)ext_addr(vt);
	rewind(f);
	while (fgets(line, sizeof(line), f) != NULL) {
		if (sscanf(line, "X %lx %767s %d %x %d %d", &va, name, &auth,
		    &div, &adiv, &key) == 6)
			strlcpy(sup, name, sizeof(sup));
		else if (sscanf(line, "R %lx %lx %d %x %d %d", &va, &to, &auth,
		    &div, &adiv, &key) == 6)
			snprintf(sup, sizeof(sup), "super %s", "?");
		else
			continue;
		if (va < from + 16 || va >= from + 16384 || (va & 7) != 0)
			continue;
		for (int i = 0; i < nsyms; i++)
			if (strncmp(syms[i].name, "__ZTV", 5) == 0 &&
			    syms[i].va > from && va >= syms[i].va)
				goto next;
		if (sup[0] == 's')
			for (int i = 0; i < nsyms; i++)
				if (syms[i].va == to)
					snprintf(sup, sizeof(sup), "super %s",
					    syms[i].name);
		u64 *at = t + (va - from) / 8;
		*at = sign(ext_addr(sup), (u64)at, auth, div, adiv, key);
		n++;
next:		;
	}
	printf("%s: %d entries\n", vt, n);
}

/* Entry slot (bytes) of the class's table of virtual functions. */
static u64
vcall(u64 obj, const char *name, const char *vt, u64 a1, u64 a2)
{
	u64 *t = (u64 *)own(vt), to = 0;

	/* by the function's address, as the table is the driver's */
	u64 want = own(name);
	for (int i = 2; i < 400; i++)
		if (strip(t[i]) == want) {
			to = want;
			break;
		}
	if (to == 0)
		errx(1, "%s isn't in %s", name, vt);
	return (((u64 (*)(u64, u64, u64))to)(obj, a1, a2));
}

/* ---- a program's connection: the driver's user client ---- */
#define	UCVT	"__ZTV40com_apple_driver_FairPlayIOKitUserClient"
static u64 driver;

struct conn { uint32_t id; u64 uc; u64 task; };
static struct conn conns[32];

static u64
uc_open(u64 task, uint32_t type)
{
	u64 uc;

	uc = ((u64 (*)(u64))own("__ZNK40com_apple_driver_FairPlayIOKitUser"
	    "Client9MetaClass5allocEv"))(own(UC "10gMetaClassE"));
	if (uc == 0)
		return (0);
	typedef u64 (*init_t)(u64, u64, u64, uint32_t);
	if ((((init_t)own(UC "12initWithTaskEP4taskPvj"))(uc, task, 0, type) &
	    1) == 0) {
		printf("the driver refuses this client\n");
		return (0);
	}
	if ((vcall(uc, UC "5startEP9IOService", UCVT, driver, 0) & 1) == 0) {
		printf("the driver's client doesn't start\n");
		return (0);
	}
	return (uc);
}

/* One call, as IOUserClient::externalMethod; *out: room, then given. */
static uint32_t
uc_call(u64 uc, uint32_t sel, void *in, uint32_t nin, void *out,
    uint32_t *nout)
{
	struct { u64 obj, func, adj; uint32_t flags, pad; u64 c0, c1; } *em;
	typedef uint32_t (*f6_t)(u64, void *, void *, void *, void *, u64);
	u64 target = 0, room = *nout;
	uint32_t kr;

	*nout = 0;
	em = (void *)vcall(uc, UC "26getTargetAndMethodForIndexEPP9IOServicej",
	    UCVT, (u64)&target, sel);
	if (em == NULL || target == 0)
		return (0xe00002c7);
	if (em->flags != 3 || (em->c0 != 0xffffffff && em->c0 != nin) ||
	    (em->c1 != 0xffffffff && em->c1 != room)) {
		printf("call %u: %u bytes in, %lu out; it takes %lu, %lu\n",
		    sel, nin, room, em->c0, em->c1);
		return (0xe00002c2);
	}
	f6_t f = (f6_t)strip(em->func);
	if (nin == 0)
		kr = f(target, out, &room, NULL, NULL, 0);
	else
		kr = f(target, in, out, (void *)(u64)nin, &room, 0);
	if (kr == 0)
		*nout = (uint32_t)room;
	return (kr);
}

static void
selftest(void)
{
	char in[4096] = "", out[4096] = "", msg[256] = "";
	uint32_t n, kr, nsels = 0, sels[64], fpmsg = 0;
	struct { u64 obj, func, adj; uint32_t flags, pad; u64 c0, c1; } *em;
	u64 uc, target;

	stage = "a client without the entitlement";
	entitled = 0;
	uc = uc_open(LOCAL, 0);
	printf("without the entitlement: %s\n", uc ? "OPENED" : "refused");
	stage = "a client";
	entitled = 1;
	if ((uc = uc_open(LOCAL, 0)) == 0)
		exit(1);
	for (uint32_t i = 0; i < 64; i++) {
		em = (void *)vcall(uc, UC "26getTargetAndMethodForIndexEPP9"
		    "IOServicej", UCVT, (u64)&target, i);
		if (em == NULL)
			continue;
		printf("selector %u: %lu in, %lu out, %s\n", i, em->c0, em->c1,
		    where(strip(em->func)));
		if (em->c0 == 0)
			sels[nsels++] = i;
		if (strstr(where(strip(em->func)), "ucSendFPMessage") != NULL)
			fpmsg = i;
	}
	for (uint32_t i = 0; i < nsels; i++) {
		stage = "a call without input";
		n = 4;
		kr = uc_call(uc, sels[i], NULL, 0, out, &n);
		printf("call %u: %#x, %u bytes: %#x\n", sels[i], kr, n,
		    *(uint32_t *)out);
	}
	stage = "an empty message";
	*(u64 *)in = (u64)msg;
	*(uint32_t *)(in + 8) = sizeof(msg);
	n = 16;
	kr = uc_call(uc, fpmsg, in, 16, out, &n);
	printf("a message of 256 zero bytes: %#x, %u bytes\n", kr, n);
	stage = "closing a client";
	(void)vcall(uc, UC "11clientCloseEv", UCVT, 0, 0);
	stage = "a second client";
	if ((uc = uc_open(LOCAL, 0)) == 0)
		exit(1);
	n = 16;
	kr = uc_call(uc, fpmsg, in, 16, out, &n);
	printf("after closing and opening again: %#x, %u bytes\n", kr, n);
	printf("SELFTEST DONE\n");
}

static void
serve(void)
{
	static struct { struct fph_request r; char d[FPH_STRUCT_MAX]; } q;
	static struct { struct fph_reply r; char d[FPH_STRUCT_MAX]; } o;
	struct conn *c;
	ssize_t n;

	printf("attached\n");	/* (apple-open waits for this) */
	for (;;) {
		stage = "waiting";
		n = read(dev, &q, sizeof(q));
		if (n < 0 && errno == EINTR)
			continue;
		if (n < (ssize_t)sizeof(q.r))
			err(1, "read");
		for (c = conns; c < conns + nitems(conns); c++)
			if (c->id == (q.r.kind == FPH_OPEN ? 0 : q.r.conn))
				break;
		if (c == conns + nitems(conns))
			c = NULL;
		if (q.r.kind == FPH_CLOSED) {
			printf("connection %u: closed\n", q.r.conn);
			stage = "closing";
			if (c != NULL) {
				(void)vcall(c->uc, UC "11clientCloseEv", UCVT,
				    0, 0);
				memset(c, 0, sizeof(*c));
			}
			continue;
		}
		memset(&o, 0, sizeof(o));
		o.r.seq = seq = q.r.seq;
		o.r.result = 0xe00002bd;
		if (q.r.kind == FPH_OPEN && c != NULL) {
			stage = "opening";
			entitled = q.r.entitled;
			printf("connection %u: process %u, type %u\n",
			    q.r.conn, q.r.pid, q.r.selector);
			c->uc = uc_open(q.r.conn, q.r.selector);
			o.r.result = c->uc != 0 ? 0 : 0xe00002c1;
			if (c->uc != 0)
				c->id = q.r.conn;
		} else if (q.r.kind == FPH_CALL && c != NULL) {
			stage = "a call";
			o.r.out_size = q.r.out_size;
			o.r.result = uc_call(c->uc, q.r.selector, q.d,
			    q.r.in_size, o.d, &o.r.out_size);
			printf("connection %u: call %u, %u bytes: %#x, %u "
			    "bytes\n", q.r.conn, q.r.selector, q.r.in_size,
			    o.r.result, o.r.out_size);
		}
		if (write(dev, &o, sizeof(o.r) + o.r.out_size) < 0)
			printf("reply: %s\n", strerror(errno));
		seq = 0;
		explicit_bzero(&q, sizeof(q));
		explicit_bzero(&o, sizeof(o));
	}
}

/* Apple's code gets no files, no network and no root. */
static void
confine(void)
{
	struct passwd *pw = getpwnam("nobody");

	if (pw == NULL || setgroups(1, &pw->pw_gid) != 0 ||
	    setgid(pw->pw_gid) != 0 || setuid(pw->pw_uid) != 0)
		err(1, "can't become nobody");
	if (cap_enter() != 0)
		err(1, "cap_enter");
}

int
main(int argc, char **argv)
{
	struct sigaction sa = { .sa_sigaction = crash, .sa_flags = SA_SIGINFO |
	    SA_ONSTACK };
	stack_t ss = { .ss_sp = malloc(65536), .ss_size = 65536 };
	char line[1024], name[768], *map;
	u64 va, size, fsize, off, to, obj, r;
	int auth, adiv, key, fd, pass, test = 0;
	unsigned div;
	FILE *f;

	if (argc == 4 && strcmp(argv[1], "-x") == 0) {
		extract_driver(argv[2], argv[3]);
		return (0);
	}
	if (argc == 3 && strcmp(argv[1], "-t") == 0) {
		test = 1;
		argv++;
	} else if (argc != 2 || argv[1][0] == '-') {
		fprintf(stderr, "usage: darwin-fairplay-host [-t] DIR\n"
		    "       darwin-fairplay-host -x KERNEL DIR\n");
		return (2);
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	sigaltstack(&ss, NULL);
	for (int s = SIGILL; s <= SIGSEGV; s++)
		if (s == SIGILL || s == SIGTRAP || s == SIGABRT ||
		    s == SIGBUS || s == SIGSEGV || s == SIGSYS)
			sigaction(s, &sa, NULL);
	snprintf(line, sizeof(line), "%s/driver", argv[1]);
	if ((fd = open(line, O_RDONLY)) < 0)
		err(1, "%s", line);
	snprintf(line, sizeof(line), "%s/driver.txt", argv[1]);
	if ((f = fopen(line, "r")) == NULL)
		err(1, "%s", line);

	while (fgets(line, sizeof(line), f) != NULL)
		if (sscanf(line, "S %lx %lx", &va, &size) == 2) {
			lo = va < lo ? va : lo;
			hi = va + size > hi ? va + size : hi;
		} else if (sscanf(line, "N %lx %767s", &va, name) == 2 &&
		    nsyms < 1024)
			syms[nsyms++] = (struct sym){ va, strdup(name) };
	/* the parts keep their distances: the code is position independent */
	size = (hi | 0x3fff) + 1 - (lo & ~0x3fffULL);
	map = mmap(NULL, size + (1 << 20), PROT_NONE,
	    MAP_ANON | MAP_PRIVATE | MAP_ALIGNED(21), -1, 0);
	if (map == MAP_FAILED)
		err(1, "mmap");
	slide = (u64)map - (lo & ~0x3fffULL);
	tramps = (uint32_t *)(map + size);
	if (mprotect(tramps, 1 << 20, PROT_READ | PROT_WRITE) != 0)
		err(1, "mprotect");

	rewind(f);
	while (fgets(line, sizeof(line), f) != NULL)
		if (sscanf(line, "S %lx %lx %lx %lx %s", &va, &size, &fsize,
		    &off, name) == 5) {
			u64 b = (va + slide) & ~0x3fffULL;
			u64 e = ((va + size + slide) | 0x3fff) + 1;

			if (mprotect((void *)b, e - b, PROT_READ | PROT_WRITE))
				err(1, "mprotect %s", name);
			if (pread(fd, (void *)(va + slide), fsize, off) !=
			    (ssize_t)fsize)
				err(1, "read %s", name);
		}
	rewind(f);
	while (fgets(line, sizeof(line), f) != NULL)
		if (sscanf(line, "R %lx %lx %d %x %d %d", &va, &to, &auth,
		    &div, &adiv, &key) == 6)
			*(u64 *)(va + slide) = sign(to + slide, va + slide,
			    auth, div, adiv, key);
		else if (sscanf(line, "X %lx %767s %d %x %d %d", &va, name,
		    &auth, &div, &adiv, &key) == 6)
			*(u64 *)(va + slide) = sign(ext_addr(name),
			    va + slide, auth, div, adiv, key);
	super_table(f, "__ZTV9IOService",
	    "__ZTV30com_apple_driver_FairPlayIOKit");
	super_table(f, "__ZTV12IOUserClient",
	    "__ZTV40com_apple_driver_FairPlayIOKitUserClient");
	super_table(f, "__ZTV8OSObject", "__ZTV18FPMemoryDescriptor");
	for (size_t i = 0; i < nitems(objs); i++) {
		u64 *at, slot;

		slot_of(f, objs[i].class, objs[i].fname, &slot, &div);
		if (slot >= objs[i].size)
			errx(1, "%s is at %#lx", objs[i].name, slot);
		at = objs[i].vt + slot / 8;
		to = ext_addr(objs[i].name);
		exts[nexts - 1].fn = objs[i].fn;
		*at = sign(to, (u64)at, 1, div, 1, 0);
	}
	set_vt(&bool_true, bool_vt);
	*(void **)ext_addr("_kOSBooleanTrue") = &bool_ptr;
	for (int i = 0; i < nexts; i++) {
		uint32_t *t = tramps + TRAMP_WORDS * i;

		t[0] = 0x52800011 | i << 5;	/* mov w17, #i */
		t[1] = 0x58000070;		/* ldr x16, t + 16 */
		t[2] = 0xd61f0200;		/* br x16 */
		t[3] = 0xd503201f;
		*(u64 *)(t + 4) = (u64)fp_enter;
	}
	for (pass = 0; pass < 2; pass++) {
		rewind(f);
		while (fgets(line, sizeof(line), f) != NULL)
			if (sscanf(line, "S %lx %lx %lx %lx %s", &va, &size,
			    &fsize, &off, name) == 5 &&
			    strcmp(name, "__TEXT_EXEC") == 0 && pass == 1) {
				u64 b = (va + slide) & ~0x3fffULL;
				u64 e = ((va + size + slide) | 0x3fff) + 1;

				__builtin___clear_cache((char *)b, (char *)e);
				if (mprotect((void *)b, e - b,
				    PROT_READ | PROT_EXEC) != 0)
					err(1, "mprotect code");
			}
	}
	__builtin___clear_cache((char *)tramps, (char *)tramps + (1 << 20));
	if (mprotect(tramps, 1 << 20, PROT_READ | PROT_EXEC) != 0)
		err(1, "mprotect");
	printf("loaded at %p; %d names of the kernel's, %d of its own\n", map,
	    nexts, nsyms);

	fclose(f);
	close(fd);
	if (!test) {
		if ((dev = open("/dev/" FPH_DEVICE, O_RDWR | O_CLOEXEC)) < 0)
			err(1, "/dev/" FPH_DEVICE);
		confine();
	}

	stage = "making its classes";
	((void (*)(void))own("__GLOBAL__sub_I_FairPlayMemoryDescriptor.cpp"))();
	((void (*)(void))own("__GLOBAL__sub_I_FairPlayIOKitUserClient.cpp"))();
	((void (*)(void))own("__GLOBAL__sub_I_FairPlayIOKit.cpp"))();

	stage = "making the driver's object";
	obj = ((u64 (*)(u64))own("__ZNK30com_apple_driver_FairPlayIOKit"
	    "9MetaClass5allocEv"))(
	    own("__ZN30com_apple_driver_FairPlayIOKit10gMetaClassE"));
	printf("object %#lx\n", obj);
	if (obj == 0)
		return (1);
#define	VT	"__ZTV30com_apple_driver_FairPlayIOKit"
	stage = "init";
	r = vcall(obj, "__ZN30com_apple_driver_FairPlayIOKit4initEP12"
	    "OSDictionary", VT, 0, 0);
	printf("init: %d\n", (int)r & 1);
	stage = "probe";
	int score = 1000;
	r = vcall(obj, "__ZN30com_apple_driver_FairPlayIOKit5probeEP9IOService"
	    "Pi", VT, (u64)calloc(1, 4096), (u64)&score);
	printf("probe: %#lx, score %d\n", r, score);
	stage = "start";
	r = vcall(obj, "__ZN30com_apple_driver_FairPlayIOKit5startEP9"
	    "IOService", VT, (u64)calloc(1, 4096), 0);
	printf("start: %d\n", (int)r & 1);
	if ((r & 1) == 0)
		return (1);
	driver = obj;
	if (dev >= 0)
		serve();
	else
		selftest();
	return (0);
}
