/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * macOS's memory that isn't used leaves RAM, though nothing is short of it.
 *
 * macOS starts ~500 processes, and an application needs few of them: most of
 * their memory is used at the start and then no more.  FreeBSD pages out only
 * when memory is short, so all of it stayed (2.2 GB of data, 1 GB of Apple's
 * shared cache).
 *
 * A kernel process of ours looks at the pages every so often: a page's
 * reference bits, which the look clears, tell whether any process used it
 * since the last one.  Pages unused for compat.darwin.idle_secs go:
 *
 *  - the processes' data (anonymous memory of the jails whose root has a
 *    shared region) to swap; without swap only what is clean;
 *  - the shared cache's files' pages are freed, and read again when needed
 *    (darwin_sr_idle_look(), darwin_shared_region.c).
 *
 * compat.darwin.idle_sweep=SECS does it once with the data unused for so few
 * seconds: apple-open's daemon sets it when macOS has started.
 *
 * Wired pages stay, as do the GPU's buffers and the windows' images
 * (OBJT_PHYS).
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/jail.h>
#include <sys/kernel.h>
#include <sys/kthread.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/mutex.h>
#include <sys/proc.h>
#include <sys/rwlock.h>
#include <sys/sx.h>
#include <sys/sysctl.h>
#include <sys/ucred.h>

#include <vm/vm.h>
#include <vm/vm_param.h>
#include <vm/pmap.h>
#include <vm/vm_object.h>
#include <vm/vm_page.h>
#include <vm/vm_pageout.h>
#include <vm/vm_pager.h>
#include <vm/swap_pager.h>

#include <compat/darwin/darwin.h>

#define	IDLE_SECS	600
#define	IDLE_MAXSECS	7200		/* the looks fit an age */
#define	IDLE_LOOKS	10		/* in that time, or more */
#define	IDLE_PERIOD	60		/* seconds between two at most */
#define	SWEEP_MAXSECS	60

#define	AGE_MAX		0x7f
#define	AGE_USED	0x80		/* used since the last look */
#define	CLUSTER		32		/* pages written at once */
#define	SWAP_RESERVE	(64 * 1024 * 1024 / PAGE_SIZE)	/* left free */
#define	MAX_JAILS	4

static MALLOC_DEFINE(M_DARWIN_IDLE, "darwin_idle", "Darwin idle pages");

static struct mtx idle_mtx;
MTX_SYSINIT(darwin_idle, &idle_mtx, "darwin idle", MTX_DEF);
static struct proc *idle_proc;
static bool idle_stop;				/* idle_mtx */
static int idle_sweep;				/* idle_mtx: seconds, or 0 */
static int idle_secs = IDLE_SECS;		/* idle_mtx */
TUNABLE_INT("compat.darwin.idle_secs", &idle_secs);

static uint8_t *idle_age;			/* of vm_page_array's pages */
static struct prison *idle_jails[MAX_JAILS];	/* compared only */
static int idle_njails;

/* pages, since the module was loaded */
static u_long idle_cache_freed, idle_data_freed, idle_data_written;

/* The jails with macOS in them. */
static void
idle_find_jails(void)
{
	struct prison *pr;

	idle_njails = 0;
	sx_slock(&allprison_lock);
	TAILQ_FOREACH(pr, &allprison, pr_list)
		if (idle_njails < MAX_JAILS && pr->pr_root != NULL &&
		    darwin_sr_has_root(pr->pr_root))
			idle_jails[idle_njails++] = pr;
	sx_sunlock(&allprison_lock);
}

/*
 * Whether m is data of a macOS process, on a paging queue.  Without the lock
 * of its object it may change meanwhile: objects are type-stable, and what
 * their cred points to is only read, so the answer is wrong at worst.
 */
static bool
idle_data_page(vm_page_t m)
{
	struct ucred *cr;
	vm_object_t obj;
	int i, q;

	q = vm_page_astate_load(m).queue;
	if (q != PQ_ACTIVE && q != PQ_INACTIVE && q != PQ_LAUNDRY)
		return (false);
	if ((m->oflags & VPO_UNMANAGED) != 0 ||
	    (m->flags & (PG_FICTITIOUS | PG_MARKER)) != 0)
		return (false);
	obj = atomic_load_ptr(&m->object);
	if (obj == NULL || (obj->flags & (OBJ_SWAP | OBJ_DEAD)) != OBJ_SWAP)
		return (false);
	if ((cr = atomic_load_ptr(&obj->cred)) == NULL)
		return (false);
	for (i = 0; i < idle_njails; i++)
		if (cr->cr_prison == idle_jails[i])
			return (true);
	return (false);
}

/*
 * Frees page m (its object write-locked) if it is clean and nothing holds it.
 */
bool
darwin_idle_free(vm_page_t m)
{

	if (!vm_page_tryxbusy(m))
		return (false);
	if (!vm_page_wired(m) && vm_page_all_valid(m)) {
		if ((m->a.flags & PGA_SWAP_FREE) != 0)
			vm_pager_page_unswapped(m);
		vm_page_test_dirty(m);
		if (m->dirty == 0 && vm_page_try_remove_all(m) &&
		    m->dirty == 0) {
			vm_page_free(m);
			return (true);
		}
	}
	vm_page_xunbusy(m);
	return (false);
}

/* m busied and read-only, to be written to swap; false if it can't be. */
static bool
idle_writable(vm_page_t m, int looks)
{

	if (m == NULL || (idle_age[m - vm_page_array] & AGE_MAX) < looks ||
	    !vm_page_tryxbusy(m))
		return (false);
	if (!vm_page_wired(m) && vm_page_all_valid(m)) {
		vm_page_test_dirty(m);
		if (m->dirty == VM_PAGE_BITS_ALL && vm_page_try_remove_write(m))
			return (true);
	}
	vm_page_xunbusy(m);
	return (false);
}

/*
 * Page m, unused for so many looks, leaves memory; if it has to be written
 * to swap first, its neighbours in the object that are as old go with it.
 */
static void
idle_evict(vm_page_t m, int looks)
{
	vm_page_t mc[CLUSTER], n;
	vm_object_t obj;
	vm_pindex_t first;
	int count, i;

	if ((obj = atomic_load_ptr(&m->object)) == NULL)
		return;
	VM_OBJECT_WLOCK(obj);
	if (m->object != obj || !idle_data_page(m))
		goto out;
	if (darwin_idle_free(m)) {
		idle_data_freed++;
		goto out;
	}
	if (swap_pager_avail < SWAP_RESERVE || !idle_writable(m, looks))
		goto out;

	/* back to the cluster's boundary, then on to the next one */
	first = m->pindex;
	for (count = 1; first % CLUSTER != 0; first--, count++) {
		n = vm_page_lookup(obj, first - 1);
		if (!idle_writable(n, looks))
			break;
		mc[CLUSTER - count] = n;
	}
	for (i = 1; i < count; i++)	/* mc's end to its start, in order */
		mc[i - 1] = mc[CLUSTER - count + i];
	mc[count - 1] = m;
	while ((first + count) % CLUSTER != 0) {
		n = vm_page_lookup(obj, first + count);
		if (!idle_writable(n, looks))
			break;
		mc[count++] = n;
	}
	/* (unlocks the object meanwhile, which may end) */
	(void)vm_pageout_flush(mc, count, VM_PAGER_PUT_SYNC |
	    VM_PAGER_PUT_NOREUSE, NULL);
	idle_data_written += count;
	for (i = 0; i < count; i++)
		if (vm_page_lookup(obj, first + i) == mc[i] &&
		    !pmap_is_referenced(mc[i]) && darwin_idle_free(mc[i]))
			idle_data_freed++;
out:
	VM_OBJECT_WUNLOCK(obj);
}

/*
 * A look at the processes' data.  The pages of a superpage have one reference
 * bit: all are asked before it is cleared for any.
 */
static void
idle_data_look(int looks)
{
	vm_page_t m;
	long i;

	idle_find_jails();
	if (idle_njails == 0)
		return;
	for (i = 0; i < vm_page_array_size; i++) {
		if ((i & 0xfff) == 0)
			maybe_yield();
		m = &vm_page_array[i];
		if (!idle_data_page(m))
			idle_age[i] = 0;
		else if (pmap_is_referenced(m))
			idle_age[i] = AGE_USED;
	}
	for (i = 0; i < vm_page_array_size; i++) {
		if ((i & 0xfff) == 0)
			maybe_yield();
		m = &vm_page_array[i];
		if (!idle_data_page(m)) {
			idle_age[i] = 0;
			continue;
		}
		if (pmap_ts_referenced(m) != 0)
			idle_age[i] = AGE_USED;
		if (idle_age[i] == AGE_USED) {
			/* the page daemon wants to know, too */
			vm_page_aflag_set(m, PGA_REFERENCED);
			idle_age[i] = 0;
		} else if (idle_age[i] < AGE_MAX)
			idle_age[i]++;
	}
	for (i = 0; i < vm_page_array_size && !idle_stop; i++) {
		if ((i & 0xfff) == 0)
			maybe_yield();
		if (idle_age[i] >= looks)
			idle_evict(&vm_page_array[i], looks);
	}
}

static void
idle_main(void *arg __unused)
{
	int period, secs, sweep;

	idle_age = malloc(vm_page_array_size, M_DARWIN_IDLE, M_WAITOK | M_ZERO);
	mtx_lock(&idle_mtx);
	while (!idle_stop) {
		if ((sweep = idle_sweep) != 0) {
			/* what was used until now doesn't count */
			mtx_unlock(&idle_mtx);
			idle_data_look(AGE_MAX + 1);
			mtx_lock(&idle_mtx);
			if (!idle_stop)
				msleep(&idle_stop, &idle_mtx, 0, "dswept",
				    sweep * hz);
			mtx_unlock(&idle_mtx);
			idle_data_look(1);
			mtx_lock(&idle_mtx);
			idle_sweep = 0;
			continue;
		}
		/* (loader.conf's isn't checked) */
		secs = MAX(0, MIN(idle_secs, IDLE_MAXSECS));
		period = MAX(1, MIN(secs / IDLE_LOOKS, IDLE_PERIOD));
		if (msleep(&idle_secs, &idle_mtx, 0, "didle",
		    secs == 0 ? 0 : period * hz) != EWOULDBLOCK)
			continue;	/* other seconds, a sweep, or the end */
		mtx_unlock(&idle_mtx);
		idle_cache_freed += darwin_sr_idle_look(howmany(secs, period));
		idle_data_look(howmany(secs, period));
		mtx_lock(&idle_mtx);
	}
	mtx_unlock(&idle_mtx);
	free(idle_age, M_DARWIN_IDLE);
	kproc_exit(0);
}

static int
idle_sysctl(SYSCTL_HANDLER_ARGS)
{
	int *var = arg1, max = arg2, error, v;

	v = *var;
	error = sysctl_handle_int(oidp, &v, 0, req);
	if (error != 0 || req->newptr == NULL)
		return (error);
	if (v < 0 || v > max)
		return (EINVAL);
	mtx_lock(&idle_mtx);
	if (var == &idle_sweep && (idle_proc == NULL || idle_sweep != 0))
		error = EBUSY;		/* no macOS yet, or at it */
	else if (var != &idle_sweep || idle_secs != 0) {
		*var = v;
		wakeup(&idle_secs);
	}
	mtx_unlock(&idle_mtx);
	return (error);
}
SYSCTL_DECL(_compat_darwin);
SYSCTL_PROC(_compat_darwin, OID_AUTO, idle_secs,
    CTLTYPE_INT | CTLFLAG_RWTUN | CTLFLAG_NOFETCH | CTLFLAG_MPSAFE,
    &idle_secs, IDLE_MAXSECS, idle_sysctl, "I",
    "macOS's memory unused for so many seconds leaves RAM (0: never)");
SYSCTL_PROC(_compat_darwin, OID_AUTO, idle_sweep,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_MPSAFE, &idle_sweep, SWEEP_MAXSECS,
    idle_sysctl, "I",
    "Set to page out, once, process data unused for the next so many seconds");
SYSCTL_ULONG(_compat_darwin, OID_AUTO, idle_cache_freed, CTLFLAG_RD,
    &idle_cache_freed, 0, "Unused pages of the dyld shared cache freed");
SYSCTL_ULONG(_compat_darwin, OID_AUTO, idle_data_freed, CTLFLAG_RD,
    &idle_data_freed, 0, "Unused pages of process data freed");
SYSCTL_ULONG(_compat_darwin, OID_AUTO, idle_data_written, CTLFLAG_RD,
    &idle_data_written, 0, "Of them, pages written to swap for it");

/* Starts it, with the first shared region. */
void
darwin_idle_start(void)
{
	static bool started;
	bool first;
	int error;

	mtx_lock(&idle_mtx);
	first = !started;
	started = true;
	mtx_unlock(&idle_mtx);
	if (!first)
		return;
	error = kproc_create(idle_main, NULL, &idle_proc, 0, 0, "darwin_idle");
	if (error != 0) {
		idle_proc = NULL;
		printf("darwin: macOS's unused memory stays: %d\n", error);
	}
}

void
darwin_idle_fini(void)
{

	mtx_lock(&idle_mtx);
	if (idle_proc != NULL) {
		idle_stop = true;
		wakeup(&idle_secs);
		wakeup(&idle_stop);
		/* kproc_exit()'s wakeup; it is in the kernel's code by then */
		msleep(idle_proc, &idle_mtx, 0, "didlex", 0);
	}
	mtx_unlock(&idle_mtx);
}
