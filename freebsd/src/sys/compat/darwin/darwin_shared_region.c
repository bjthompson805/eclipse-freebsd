/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * The shared region (xnu osfmk/vm/vm_shared_region.c, bsd/vm/vm_unix.c):
 * Apple's dyld shared cache, mapped and slid once and shared by every
 * arm64e process of the Apple root (docs/darwin.md, "Darling and Apple").
 * Without it each process maps the cache itself (DYLD_SHARED_REGION=private)
 * and keeps its own slid copy of the cache's data, ~80 MB a process, which
 * launchd's hundred services don't fit in.
 *
 *  - A region per root directory, made when the first arm64e image
 *    there is exec'd.  It has its own A keys (IA, DA): every process
 *    using it gets them at exec (darwin_exec_setregs) and keeps its own
 *    B keys, as xnu gives the processes of a shared region its jop key.
 *    So pointers the kernel signs with those keys are valid in all of
 *    them.  The region's range, SHARED_REGION_BASE_ARM64 and _SIZE, is
 *    reserved in each such process at exec with a guard.
 *  - shared_region_map_and_slide_2_np (536), from the first process's
 *    dyld: the cache files and their mappings.  The kernel picks the slide
 *    (random, below the first file's sf_slide, 16 KiB aligned) and builds
 *    the region: mappings without slide info are the file's pages;
 *    a mapping with slide info (VM_PROT_SLIDE; v5, the only kind arm64e
 *    caches have) is an anonymous object shadowing the file, which holds
 *    a slid copy of each page that has pointers to rebase (auth pointers
 *    signed with the region's keys), the other pages coming from the file;
 *    the dynamic config data (sf_fd -1) is copied from the caller.  Every
 *    process maps them copy-on-write: what it writes stays its own.  With
 *    vm.pmap.shared_tables=1 (loader.conf) the processes also share the page
 *    tables of the read-only parts (docs/shared-page-tables.md).
 *  - shared_region_check_np (294): maps the region into the caller, if it
 *    isn't yet, and returns its address (its first mapping, the cache's
 *    header); ENOMEM while it is empty, EINVAL for a process without one.
 *
 * Where this differs from xnu (my choices): pages are slid when the region
 * is built, not at fault; the region lives until darwin.ko unloads or
 * compat.darwin.shared_region_drop is set (a cache replaced on disk then
 * gets a new region); xnu's per-team and browser regions aren't made (one
 * region and one key per root); a process that isn't arm64e doesn't get a
 * region and maps the cache privately (darwin_apple_exec_env()).
 *
 * Pages of the files that no process has used for a while are freed, though
 * nothing is short of memory (darwin_sr_idle()): they are read again when
 * needed.  FreeBSD alone would keep them: 1 GB with macOS idle.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/capsicum.h>
#include <sys/file.h>
#include <sys/filedesc.h>
#include <sys/imgact.h>
#include <sys/kernel.h>
#include <sys/kthread.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/mutex.h>
#include <sys/proc.h>
#include <sys/refcount.h>
#include <sys/rwlock.h>
#include <sys/sx.h>
#include <sys/sysctl.h>
#include <sys/vnode.h>

#include <vm/vm.h>
#include <vm/vm_param.h>
#include <vm/pmap.h>
#include <vm/vm_extern.h>
#include <vm/vm_map.h>
#include <vm/vm_object.h>
#include <vm/vm_page.h>

#include <machine/cpufunc.h>
#include <machine/elf.h>
#include <machine/md_var.h>
#include <machine/vmparam.h>

#include <compat/darwin/darwin.h>

static MALLOC_DEFINE(M_DARWIN_SR, "darwin_sr", "Darwin shared regions");

/* osfmk/mach/shared_region.h, vm_prot.h, dyld_pager.h */
#define	D_SR_BASE		0x180000000ULL	/* SHARED_REGION_BASE_ARM64 */
/*
 * SHARED_REGION_SIZE_ARM64 is 0x180000000 in the xnu sources at hand, but
 * macOS 27's cache needs more: its sharedRegionSize is 0x1cbb28000, and the
 * slide adds up to its maxSlide, 0x20000000.  8 GiB covers it.
 */
#define	D_SR_SIZE		0x200000000ULL
#define	D_SR_MAX_FILES		256	/* _SR_FILE_MAPPINGS_MAX_FILES */
#define	D_SR_MAX_MAPPINGS	(D_SR_MAX_FILES * 8)	/* SFM_MAX */
#define	D_SR_SLIDE_ALIGN	(16 * 1024)	/* SLIDE_AMOUNT_MASK */
#define	D_VM_PROT_SLIDE		0x20
#define	D_DYLD_VM_END_MWL	(~(uint64_t)0)

/* dyld_cache_format.h: struct dyld_cache_slide_info5 */
#define	D_SLIDE_V5_HDR		24	/* up to page_starts */
#define	D_SLIDE_V5_NO_REBASE	0xffff
#define	D_SLIDE_INFO_MAX	(16 * 1024 * 1024)

#define	D_SR_CHUNK		(1024 * 1024)	/* file read per slide pass */

/* struct shared_file_np */
struct d_shared_file {
	int32_t		sf_fd;
	uint32_t	sf_mappings_count;
	uint32_t	sf_slide;
};
CTASSERT(sizeof(struct d_shared_file) == 12);

/* struct shared_file_mapping_slide_np */
struct d_shared_mapping {
	uint64_t	sms_address;
	uint64_t	sms_size;
	uint64_t	sms_file_offset;
	uint64_t	sms_slide_size;
	uint64_t	sms_slide_start;
	int32_t		sms_max_prot;
	int32_t		sms_init_prot;
};
CTASSERT(sizeof(struct d_shared_mapping) == 48);

/* One mapping of a built region. */
struct darwin_sr_map {
	vm_offset_t	start;
	vm_size_t	size;
	vm_object_t	object;		/* a reference */
	vm_ooffset_t	offset;
	vm_prot_t	prot;
	vm_prot_t	maxprot;
	uint8_t		*age;		/* darwin_sr_idle's; or NULL */
};

struct darwin_sr {
	LIST_ENTRY(darwin_sr) link;
	bool		dropped;	/* off the list */
	u_int		refs;		/* the list's, processes' */
	struct vnode	*root;		/* a reference */
	struct ptrauth_key ia;		/* the region's A keys */
	struct ptrauth_key da;
	struct sx	lock;		/* the rest */
	bool		built;
	vm_offset_t	start;		/* the first mapping: the header */
	int		nmaps;
	struct darwin_sr_map *maps;
	struct pmap_shared *tables;	/* shared page tables, or NULL */
};

static void	darwin_sr_idle_start(void);

static LIST_HEAD(, darwin_sr) darwin_srs = LIST_HEAD_INITIALIZER(darwin_srs);
static struct mtx darwin_sr_mtx;
MTX_SYSINIT(darwin_sr, &darwin_sr_mtx, "darwin shared regions", MTX_DEF);

void
darwin_sr_hold(struct darwin_sr *sr)
{

	if (sr != NULL)
		refcount_acquire(&sr->refs);
}

void
darwin_sr_rele(struct darwin_sr *sr)
{
	int i;

	if (sr == NULL || !refcount_release(&sr->refs))
		return;
	pmap_shared_rele(sr->tables);
	for (i = 0; i < sr->nmaps; i++) {
		vm_object_deallocate(sr->maps[i].object);
		free(sr->maps[i].age, M_DARWIN_SR);
	}
	free(sr->maps, M_DARWIN_SR);
	vrele(sr->root);
	sx_destroy(&sr->lock);
	free(sr, M_DARWIN_SR);
}

/* The region of root, made if needed; held. */
static struct darwin_sr *
darwin_sr_lookup(struct vnode *root)
{
	struct darwin_sr *sr, *nsr;

	nsr = malloc(sizeof(*nsr), M_DARWIN_SR, M_WAITOK | M_ZERO);
	mtx_lock(&darwin_sr_mtx);
	LIST_FOREACH(sr, &darwin_srs, link)
		if (sr->root == root) {
			darwin_sr_hold(sr);
			mtx_unlock(&darwin_sr_mtx);
			free(nsr, M_DARWIN_SR);
			return (sr);
		}
	sr = nsr;
	refcount_init(&sr->refs, 2);	/* the list's and the caller's */
	vref(root);
	sr->root = root;
	arc4random_buf(&sr->ia, sizeof(sr->ia));
	arc4random_buf(&sr->da, sizeof(sr->da));
	sx_init(&sr->lock, "darwin shared region");
	LIST_INSERT_HEAD(&darwin_srs, sr, link);
	mtx_unlock(&darwin_sr_mtx);
	return (sr);
}

/*
 * Exec of an arm64e image in the Apple root, after its image is mapped:
 * the region of its root (made if needed) and the guard over the region's
 * range in its new address space.  darwin_sr_setregs() gives it the keys.
 */
void
darwin_sr_exec(struct thread *td, struct proc *p, vm_map_t map)
{
	struct darwin_sr *sr;
	struct pwd *pwd;

	pwd = pwd_hold(td);
	sr = darwin_sr_lookup(pwd->pwd_rdir != NULL ? pwd->pwd_rdir :
	    rootvnode);
	pwd_drop(pwd);
	/* No shared tables, if exec kept the pmap, until darwin_sr_enter(). */
	pmap_shared_depart(vm_map_pmap(map), D_SR_BASE, D_SR_BASE + D_SR_SIZE);
	(void)vm_map_fixed(map, NULL, 0, D_SR_BASE, D_SR_SIZE, VM_PROT_NONE,
	    VM_PROT_NONE, MAP_CREATE_GUARD | MAP_CHECK_EXCL);
	darwin_pdata_set_sr(p, sr, false);	/* takes the reference */
}

/* After exec_setregs (new random keys): the region's A keys. */
void
darwin_sr_setregs(struct thread *td)
{
	struct darwin_sr *sr;

	if ((sr = darwin_pdata_sr(td->td_proc, NULL)) == NULL)
		return;
	td->td_md.md_ptrauth_user.apia = sr->ia;
	td->td_md.md_ptrauth_user.apda = sr->da;
	darwin_sr_rele(sr);
}

/* Maps the built region into td's process (sr->lock held). */
static int
darwin_sr_enter(struct thread *td, struct darwin_sr *sr)
{
	vm_map_t map = &td->td_proc->p_vmspace->vm_map;
	struct darwin_sr_map *m;
	int i, rv;

	sx_assert(&sr->lock, SA_LOCKED);
	/*
	 * Before the mappings, so that no later change to them is missed.  A
	 * pmap with another region's tables keeps those, and shares nothing
	 * of this one.
	 */
	if (sr->tables != NULL)
		(void)pmap_shared_attach(vm_map_pmap(map), sr->tables);
	for (i = 0; i < sr->nmaps; i++) {
		m = &sr->maps[i];
		vm_object_reference(m->object);
		/* over the guard (no MAP_CHECK_EXCL) */
		rv = vm_map_fixed(map, m->object, m->offset, m->start, m->size,
		    m->prot, m->maxprot, MAP_COPY_ON_WRITE);
		if (rv != KERN_SUCCESS) {
			vm_object_deallocate(m->object);
			/* no shared tables where mappings are missing */
			pmap_remove(vm_map_pmap(map), D_SR_BASE,
			    D_SR_BASE + D_SR_SIZE);
			return (vm_mmap_to_errno(rv));
		}
	}
	darwin_pdata_set_sr_mapped(td->td_proc);
	return (0);
}

/*
 * Signs n pointers in place with the region's A keys: the user's keys are
 * loaded in place of the kernel's for the loop, with interrupts off, and
 * nothing in between calls anything (the kernel's own return addresses are
 * signed with its IA key).  The M5 gives the same result as user mode for
 * the same keys (tested).
 */
struct darwin_sr_sign {
	uint8_t		*loc;
	uint64_t	value;
	uint64_t	modifier;
	bool		data;
};

#define	D_APIAKEYLO	"S3_0_C2_C1_0"
#define	D_APIAKEYHI	"S3_0_C2_C1_1"
#define	D_APDAKEYLO	"S3_0_C2_C2_0"
#define	D_APDAKEYHI	"S3_0_C2_C2_1"

static void
darwin_sr_sign(const struct darwin_sr *sr, struct darwin_sr_sign *s, int n)
{
	uint64_t ilo, ihi, dlo, dhi, v;
	register_t intr;
	int i;

	if ((elf_hwcap & HWCAP_PACA) == 0) {
		for (i = 0; i < n; i++)		/* no pointer auth: plain */
			memcpy(s[i].loc, &s[i].value, sizeof(s[i].value));
		return;
	}
	intr = intr_disable();
	__asm __volatile("mrs %0, " D_APIAKEYLO : "=r"(ilo));
	__asm __volatile("mrs %0, " D_APIAKEYHI : "=r"(ihi));
	__asm __volatile("mrs %0, " D_APDAKEYLO : "=r"(dlo));
	__asm __volatile("mrs %0, " D_APDAKEYHI : "=r"(dhi));
	__asm __volatile("msr " D_APIAKEYLO ", %0" :: "r"(sr->ia.pa_key_lo));
	__asm __volatile("msr " D_APIAKEYHI ", %0" :: "r"(sr->ia.pa_key_hi));
	__asm __volatile("msr " D_APDAKEYLO ", %0" :: "r"(sr->da.pa_key_lo));
	__asm __volatile("msr " D_APDAKEYHI ", %0" :: "r"(sr->da.pa_key_hi));
	isb();
	for (i = 0; i < n; i++) {
		v = s[i].value;
		if (s[i].data)
			__asm __volatile(".arch_extension pauth\n\tpacda %0, %1"
			    : "+r"(v) : "r"(s[i].modifier));
		else
			__asm __volatile(".arch_extension pauth\n\tpacia %0, %1"
			    : "+r"(v) : "r"(s[i].modifier));
		s[i].value = v;
	}
	__asm __volatile("msr " D_APIAKEYLO ", %0" :: "r"(ilo));
	__asm __volatile("msr " D_APIAKEYHI ", %0" :: "r"(ihi));
	__asm __volatile("msr " D_APDAKEYLO ", %0" :: "r"(dlo));
	__asm __volatile("msr " D_APDAKEYHI ", %0" :: "r"(dhi));
	isb();
	intr_restore(intr);
	for (i = 0; i < n; i++)
		memcpy(s[i].loc, &s[i].value, sizeof(s[i].value));
}

/*
 * Rebases one slide page (xnu vm_shared_region_slide_page_v5) at page,
 * which is at uaddr in the region: each pointer of the chain becomes
 * runtimeOffset + value_add + slide, signed if it is an auth one, with the
 * high 8 bits put back if it isn't.
 */
static int
darwin_sr_slide_page_v5(const struct darwin_sr *sr, uint8_t *page,
    uint32_t page_size, uint16_t start, uint64_t value_add, uint32_t slide,
    uint64_t uaddr, struct darwin_sr_sign *sign)
{
	uint64_t raw, value, disc, off, delta;
	int n = 0;

	off = 0;
	delta = start;
	do {
		off += delta;
		if (off + sizeof(raw) > page_size)
			return (EINVAL);
		memcpy(&raw, page + off, sizeof(raw));
		delta = ((raw & 0x7ff0000000000000ULL) >> 52) * sizeof(raw);
		value = (raw & 0x3ffffffffULL) + value_add + slide;
		if ((raw & (1ULL << 63)) != 0) {
			disc = (raw >> 34) & 0xffff;
			if ((raw & (1ULL << 50)) != 0)	/* address diversity */
				disc = ((uaddr + off) & 0x0000ffffffffffffULL) |
				    (disc << 48);
			sign[n].loc = page + off;
			sign[n].value = value;
			sign[n].modifier = disc;
			sign[n].data = (raw & (1ULL << 51)) != 0;
			n++;
		} else {
			value += (raw << 22) & 0xff00000000000000ULL;
			memcpy(page + off, &value, sizeof(value));
		}
	} while (delta != 0);
	darwin_sr_sign(sr, sign, n);
	return (0);
}

/* Copies len bytes (whole pages) from buf into obj's pages from pindex. */
static void
darwin_sr_fill(vm_object_t obj, vm_pindex_t pindex, const uint8_t *buf,
    size_t len)
{
	vm_page_t m;
	size_t i;

	VM_OBJECT_WLOCK(obj);
	for (i = 0; i < len; i += PAGE_SIZE) {
		m = vm_page_grab(obj, pindex + atop(i), VM_ALLOC_NORMAL);
		memcpy((void *)PHYS_TO_DMAP(VM_PAGE_TO_PHYS(m)), buf + i,
		    PAGE_SIZE);
		vm_page_valid(m);
		vm_page_set_dirty(m);
		vm_page_activate(m);
		vm_page_xunbusy(m);
	}
	VM_OBJECT_WUNLOCK(obj);
}

/* An anonymous object for len bytes; one we map in many processes. */
static vm_object_t
darwin_sr_anon(vm_object_t backing, vm_ooffset_t off, vm_size_t len)
{
	vm_object_t obj = backing;

	if (backing != NULL)
		vm_object_reference(backing);	/* becomes the shadow's */
	if (backing != NULL)
		vm_object_shadow(&obj, &off, len, NULL, false);
	else
		obj = vm_object_allocate_anon(atop(len), NULL, NULL);
	VM_OBJECT_WLOCK(obj);
	vm_object_clear_flag(obj, OBJ_ONEMAPPING);
	VM_OBJECT_WUNLOCK(obj);
	return (obj);
}

/*
 * A mapping with slide info: the shadow of the file's object over it, with
 * the slid pages.  si/sisize: the slide info (from the file).
 */
static int
darwin_sr_slide_mapping(struct thread *td, struct darwin_sr *sr,
    struct vnode *vp, const struct d_shared_mapping *sm, const uint8_t *si,
    size_t sisize, uint32_t slide, vm_object_t *objp, u_long *nslid)
{
	struct darwin_sr_sign *sign = NULL;
	uint32_t version, page_size, count, i, first, last;
	uint64_t value_add, done, len, off;
	const uint16_t *starts;
	uint8_t *buf = NULL;
	vm_object_t obj;
	ssize_t resid;
	int error = 0;

	if (sisize < D_SLIDE_V5_HDR)
		return (EINVAL);
	memcpy(&version, si, 4);
	memcpy(&page_size, si + 4, 4);
	memcpy(&count, si + 8, 4);
	memcpy(&value_add, si + 16, 8);
	if (version != 5) {
		uprintf("darwin: shared cache slide info v%u: only v5 is "
		    "supported\n", version);
		return (ENOTSUP);
	}
	if ((page_size != 4096 && page_size != 16384) ||
	    page_size < PAGE_SIZE || (sm->sms_size % page_size) != 0 ||
	    count > sm->sms_size / page_size ||
	    sisize < D_SLIDE_V5_HDR + (uint64_t)count * 2)
		return (EINVAL);
	starts = (const uint16_t *)(si + D_SLIDE_V5_HDR);

	obj = darwin_sr_anon(vp->v_object, sm->sms_file_offset, sm->sms_size);
	buf = malloc(D_SR_CHUNK, M_DARWIN_SR, M_WAITOK);
	sign = malloc(sizeof(*sign) * (page_size / 8), M_DARWIN_SR, M_WAITOK);
	for (done = 0; done < sm->sms_size && error == 0; done += D_SR_CHUNK) {
		len = MIN(D_SR_CHUNK, sm->sms_size - done);
		first = done / page_size;
		last = MIN(count, (done + len) / page_size);
		for (i = first; i < last; i++)
			if (starts[i] != D_SLIDE_V5_NO_REBASE)
				break;
		if (i == last)
			continue;		/* nothing to slide here */
		error = vn_rdwr(UIO_READ, vp, buf, len,
		    sm->sms_file_offset + done, UIO_SYSSPACE, 0, td->td_ucred,
		    NOCRED, &resid, td);
		if (error == 0 && resid != 0)
			error = EINVAL;
		for (i = first; i < last && error == 0; i++) {
			if (starts[i] == D_SLIDE_V5_NO_REBASE)
				continue;
			off = (uint64_t)i * page_size;
			error = darwin_sr_slide_page_v5(sr, buf + (off - done),
			    page_size, starts[i], value_add, slide,
			    sm->sms_address + off, sign);
			if (error == 0) {
				darwin_sr_fill(obj, atop(off),
				    buf + (off - done), page_size);
				(*nslid)++;
			}
		}
	}
	free(sign, M_DARWIN_SR);
	free(buf, M_DARWIN_SR);
	if (error != 0) {
		vm_object_deallocate(obj);
		return (error);
	}
	*objp = obj;
	return (0);
}

/* The slide info of sm, read from the file's mapping that holds it. */
static int
darwin_sr_slide_info(struct thread *td, struct vnode *vp,
    const struct d_shared_mapping *fm, int nfm,
    const struct d_shared_mapping *sm, uint8_t **sip)
{
	const struct d_shared_mapping *lm;
	uint64_t s = sm->sms_slide_start, n = sm->sms_slide_size;
	ssize_t resid;
	uint8_t *si;
	int error, i;

	if (n == 0 || n > D_SLIDE_INFO_MAX)
		return (EINVAL);
	for (i = 0; i < nfm; i++) {
		lm = &fm[i];
		if (s >= lm->sms_address && s + n >= s &&
		    s + n <= lm->sms_address + lm->sms_size)
			break;
	}
	if (i == nfm)
		return (EINVAL);
	si = malloc(n, M_DARWIN_SR, M_WAITOK);
	error = vn_rdwr(UIO_READ, vp, si, n,
	    lm->sms_file_offset + (s - lm->sms_address), UIO_SYSSPACE, 0,
	    td->td_ucred, NOCRED, &resid, td);
	if (error == 0 && resid != 0)
		error = EINVAL;
	if (error != 0) {
		free(si, M_DARWIN_SR);
		return (error);
	}
	*sip = si;
	return (0);
}

/* The dynamic config data (sf_fd -1): sm's bytes at its file offset in td. */
static int
darwin_sr_data(const struct d_shared_mapping *sm, vm_object_t *objp)
{
	vm_object_t obj;
	uint8_t *buf;
	int error;

	if (sm->sms_size > 16 * 1024 * 1024)
		return (EINVAL);
	buf = malloc(sm->sms_size, M_DARWIN_SR, M_WAITOK);
	error = copyin((void *)sm->sms_file_offset, buf, sm->sms_size);
	if (error == 0) {
		obj = darwin_sr_anon(NULL, 0, sm->sms_size);
		darwin_sr_fill(obj, 0, buf, sm->sms_size);
		*objp = obj;
	}
	free(buf, M_DARWIN_SR);
	return (error);
}

/* A cache file: a readable regular file of root's, its vnode held. */
static int
darwin_sr_file(struct thread *td, int fd, struct vnode **vpp, off_t *sizep)
{
	struct file *fp;
	struct vattr va;
	struct vnode *vp;
	int error;

	if ((error = getvnode(td, fd, &cap_mmap_rights, &fp)) != 0)
		return (error);
	vp = fp->f_vnode;
	if ((fp->f_flag & FREAD) == 0 || vp->v_type != VREG) {
		fdrop(fp, td);
		return (EINVAL);
	}
	vref(vp);
	fdrop(fp, td);
	vn_lock(vp, LK_SHARED | LK_RETRY);
	error = VOP_GETATTR(vp, &va, td->td_ucred);
	VOP_UNLOCK(vp);
	if (error == 0 && va.va_uid != 0)
		error = EPERM;			/* xnu: owned by root */
	if (error == 0 && vp->v_object == NULL)
		error = EINVAL;
	if (error != 0) {
		vrele(vp);
		return (error);
	}
	*vpp = vp;
	*sizep = va.va_size;
	return (0);
}

/* Page tables for sr's read-only parts that its processes share. */
static struct pmap_shared *
darwin_sr_tables(const struct darwin_sr_map *maps, int n)
{
	struct pmap_shared_range *r;
	struct pmap_shared *sh;
	int i;

	r = malloc(sizeof(*r) * n, M_DARWIN_SR, M_WAITOK | M_ZERO);
	for (i = 0; i < n; i++) {
		r[i].start = maps[i].start;
		r[i].end = maps[i].start + maps[i].size;
		r[i].object = maps[i].object;
		r[i].offset = maps[i].offset;
		r[i].prot = maps[i].prot;
	}
	sh = pmap_shared_create(r, n);
	free(r, M_DARWIN_SR);
	return (sh);
}

/* Builds sr from the caller's files and mappings (slid); sr->lock held. */
static int
darwin_sr_build(struct thread *td, struct darwin_sr *sr,
    struct d_shared_file *files, int nfiles, struct d_shared_mapping *sms,
    int nsms, uint32_t slide)
{
	struct darwin_sr_map *maps;
	struct d_shared_mapping *sm, *fm;
	struct vnode *vp;
	uint8_t *si;
	u_long nslid = 0;
	off_t fsize;
	int error = 0, f, i, k, n = 0;

	maps = malloc(sizeof(*maps) * nsms, M_DARWIN_SR, M_WAITOK | M_ZERO);
	fm = sms;
	for (f = 0; f < nfiles && error == 0; fm += files[f].sf_mappings_count,
	    f++) {
		if (files[f].sf_mappings_count == 0)
			continue;
		if (files[f].sf_fd == -1) {
			if (files[f].sf_mappings_count != 1) {
				error = EINVAL;
				break;
			}
			maps[n].start = fm->sms_address;
			maps[n].size = fm->sms_size;
			maps[n].prot = fm->sms_init_prot & VM_PROT_ALL;
			maps[n].maxprot = fm->sms_max_prot & VM_PROT_ALL;
			if ((error = darwin_sr_data(fm, &maps[n].object)) == 0)
				n++;
			continue;
		}
		if ((error = darwin_sr_file(td, files[f].sf_fd, &vp,
		    &fsize)) != 0)
			break;
		for (k = 0; k < (int)files[f].sf_mappings_count && error == 0;
		    k++) {
			sm = &fm[k];
			if (sm->sms_size == 0)
				continue;
			if (sm->sms_file_offset + sm->sms_size >
			    (uint64_t)fsize) {
				error = EINVAL;
				break;
			}
			maps[n].start = sm->sms_address;
			maps[n].size = sm->sms_size;
			maps[n].prot = sm->sms_init_prot & VM_PROT_ALL;
			maps[n].maxprot = sm->sms_max_prot & VM_PROT_ALL;
			if ((sm->sms_max_prot & D_VM_PROT_SLIDE) != 0 &&
			    sm->sms_slide_size != 0) {
				error = darwin_sr_slide_info(td, vp, fm,
				    files[f].sf_mappings_count, sm, &si);
				if (error == 0) {
					error = darwin_sr_slide_mapping(td, sr,
					    vp, sm, si, sm->sms_slide_size,
					    slide, &maps[n].object, &nslid);
					free(si, M_DARWIN_SR);
				}
				if (error == 0)
					maps[n++].offset = 0;
			} else {
				vm_object_reference(vp->v_object);
				maps[n].object = vp->v_object;
				maps[n++].offset = sm->sms_file_offset;
			}
		}
		vrele(vp);
	}
	if (error == 0 && n == 0)
		error = EINVAL;
	if (error != 0) {
		for (i = 0; i < n; i++)
			vm_object_deallocate(maps[i].object);
		free(maps, M_DARWIN_SR);
		return (error);
	}
	sr->maps = maps;
	sr->nmaps = n;
	sr->tables = darwin_sr_tables(maps, n);
	sr->start = maps[0].start;
	sr->built = true;
	darwin_log("darwin: shared region at %#jx (slide %#x): %d mappings, "
	    "%lu pages slid\n", (uintmax_t)sr->start, slide, n, nslid);
	return (0);
}

/* The caller's region and whether it has it mapped; NULL: none (held). */
static struct darwin_sr *
darwin_sr_mine(struct thread *td, bool *mapped)
{

	return (darwin_pdata_sr(td->td_proc, mapped));
}

/* shared_region_check_np(uint64_t *start_address) (294) */
int
darwin_shared_region_check_np(struct thread *td, void *argp)
{
	register_t *a = argp;
	uint64_t uaddr = (uint64_t)a[0], start;
	struct darwin_sr *sr;
	bool mapped;
	int error = 0;

	if (uaddr == D_DYLD_VM_END_MWL)
		return (0);	/* map_with_linking_np off: there is none */
	if ((sr = darwin_sr_mine(td, &mapped)) == NULL)
		return (EINVAL);
	if (uaddr == 0) {
		/* dyld is done with it: out of the process */
		(void)vm_map_remove(&td->td_proc->p_vmspace->vm_map, D_SR_BASE,
		    D_SR_BASE + D_SR_SIZE);
		darwin_pdata_set_sr(td->td_proc, NULL, false);
		darwin_sr_rele(sr);
		return (0);
	}
	sx_slock(&sr->lock);
	if (!sr->built)
		error = ENOMEM;
	else if (!mapped && (error = darwin_sr_enter(td, sr)) != 0)
		error = ENOMEM;
	start = sr->start;
	sx_sunlock(&sr->lock);
	darwin_sr_rele(sr);
	if (error == 0)
		error = copyout(&start, (void *)uaddr, sizeof(start));
	return (error);
}

/*
 * shared_region_map_and_slide_2_np(files_count, files, mappings_count,
 * mappings) (536)
 */
int
darwin_shared_region_map_and_slide_2_np(struct thread *td, void *argp)
{
	register_t *a = argp;
	uint32_t nfiles = (uint32_t)a[0], nsms = (uint32_t)a[2];
	struct d_shared_file *files = NULL;
	struct d_shared_mapping *sms = NULL, *sm;
	struct darwin_sr *sr;
	struct pwd *pwd;
	uint32_t slide, f, i, m;
	bool mapped, rootok;
	int error;

	if (nfiles == 0 || nsms == 0)
		return (0);		/* nothing to map, as xnu */
	if (nfiles > D_SR_MAX_FILES || nsms > D_SR_MAX_MAPPINGS)
		return (EINVAL);
	if ((sr = darwin_sr_mine(td, &mapped)) == NULL)
		return (EINVAL);
	/* xnu: the caller's root must be the region's */
	pwd = pwd_hold(td);
	rootok = (pwd->pwd_rdir != NULL ? pwd->pwd_rdir : rootvnode) ==
	    sr->root;
	pwd_drop(pwd);
	if (!rootok) {
		darwin_sr_rele(sr);
		return (EPERM);
	}
	files = malloc(sizeof(*files) * nfiles, M_DARWIN_SR, M_WAITOK);
	sms = malloc(sizeof(*sms) * nsms, M_DARWIN_SR, M_WAITOK);
	if ((error = copyin((void *)a[1], files, sizeof(*files) * nfiles)) !=
	    0 || (error = copyin((void *)a[3], sms, sizeof(*sms) * nsms)) != 0)
		goto out;

	/* the slide, below the first file's maximum */
	slide = 0;
	if (files[0].sf_slide != 0)
		slide = rounddown2(arc4random() % files[0].sf_slide,
		    D_SR_SLIDE_ALIGN);
	for (f = 0, m = 0; f < nfiles; f++) {
		if (files[f].sf_mappings_count > nsms - m) {
			error = EINVAL;
			goto out;
		}
		m += files[f].sf_mappings_count;
	}
	for (i = 0; i < m; i++) {
		sm = &sms[i];
		sm->sms_address += slide;
		if (sm->sms_slide_size != 0)
			sm->sms_slide_start += slide;
		if ((sm->sms_address & PAGE_MASK) != 0 ||
		    (sm->sms_size & PAGE_MASK) != 0 ||
		    (sm->sms_file_offset & PAGE_MASK) != 0 ||
		    sm->sms_address < D_SR_BASE ||
		    sm->sms_address + sm->sms_size < sm->sms_address ||
		    sm->sms_address + sm->sms_size > D_SR_BASE + D_SR_SIZE ||
		    (sm->sms_init_prot & ~sm->sms_max_prot & VM_PROT_ALL) !=
		    0) {
			error = EINVAL;
			goto out;
		}
		/* the dynamic data's file offset is an address: unchecked */
	}

	sx_xlock(&sr->lock);
	if (sr->built)
		error = EEXIST;		/* another process was first */
	else
		error = darwin_sr_build(td, sr, files, nfiles, sms, m, slide);
	if (error == 0 && !mapped)
		error = darwin_sr_enter(td, sr);
	sx_xunlock(&sr->lock);
	if (error == 0)
		darwin_sr_idle_start();
out:
	free(sms, M_DARWIN_SR);
	free(files, M_DARWIN_SR);
	darwin_sr_rele(sr);
	return (error);
}

/* Forgets every region: images exec'd from now on get new ones. */
static void
darwin_sr_drop_all(void)
{
	struct darwin_sr *sr;

	mtx_lock(&darwin_sr_mtx);
	while ((sr = LIST_FIRST(&darwin_srs)) != NULL) {
		LIST_REMOVE(sr, link);
		sr->dropped = true;
		mtx_unlock(&darwin_sr_mtx);
		darwin_sr_rele(sr);
		mtx_lock(&darwin_sr_mtx);
	}
	mtx_unlock(&darwin_sr_mtx);
}

static int
darwin_sr_drop_sysctl(SYSCTL_HANDLER_ARGS)
{
	int error, v = 0;

	error = sysctl_handle_int(oidp, &v, 0, req);
	if (error != 0 || req->newptr == NULL)
		return (error);
	if (v != 0)
		darwin_sr_drop_all();
	return (0);
}
SYSCTL_DECL(_compat_darwin);
SYSCTL_PROC(_compat_darwin, OID_AUTO, shared_region_drop,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_MPSAFE, NULL, 0, darwin_sr_drop_sysctl,
    "I", "Set to forget the shared regions (a new cache on disk)");

/*
 * Freeing what isn't used.  A process of ours looks at the files' resident
 * pages every so often: a page's reference bits, which the look clears, tell
 * whether any process used it since the last one.  One unused for
 * compat.darwin.cache_idle_secs is freed, as the page daemon would.
 */
#define	D_SR_IDLE_SECS		600
#define	D_SR_IDLE_MAXSECS	14400		/* looks fit an age */
#define	D_SR_IDLE_LOOKS		10		/* in that time, or more */
#define	D_SR_IDLE_PERIOD	60		/* seconds between two at most */
#define	D_SR_AGE_USED		0xff		/* used since the last look */

static struct proc *darwin_sr_idle_proc;
static bool darwin_sr_idle_stop;		/* darwin_sr_mtx */
static int darwin_sr_idle_secs = D_SR_IDLE_SECS;
TUNABLE_INT("compat.darwin.cache_idle_secs", &darwin_sr_idle_secs);
static u_long darwin_sr_idle_freed;		/* pages; darwin_sr_idle's */

/* Frees page m of obj (write-locked) if it is clean and nothing holds it. */
static bool
darwin_sr_idle_free(vm_page_t m)
{

	if (!vm_page_tryxbusy(m))
		return (false);
	if (!vm_page_wired(m) && vm_page_all_valid(m)) {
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

/*
 * A look at pages [from, to) of a mapping, which are in one 2 MB slot of
 * addresses.  The pages of a superpage have one reference bit: all are asked
 * before it is cleared for any.
 */
static u_long
darwin_sr_idle_slot(struct darwin_sr_map *mp, vm_pindex_t from, vm_pindex_t to,
    int looks)
{
	vm_object_t obj = mp->object;
	vm_pindex_t first = OFF_TO_IDX(mp->offset), i;
	vm_page_t m;
	u_long freed = 0;

	VM_OBJECT_WLOCK(obj);
	for (i = from; i < to; i++) {
		m = vm_page_lookup(obj, first + i);
		if (m == NULL)
			mp->age[i] = 0;
		else if (pmap_is_referenced(m))
			mp->age[i] = D_SR_AGE_USED;
	}
	for (i = from; i < to; i++) {
		if ((m = vm_page_lookup(obj, first + i)) == NULL)
			continue;
		if (pmap_ts_referenced(m) != 0)
			mp->age[i] = D_SR_AGE_USED;
		if (mp->age[i] == D_SR_AGE_USED) {
			/* the page daemon wants to know, too */
			vm_page_aflag_set(m, PGA_REFERENCED);
			mp->age[i] = 0;
		} else if (++mp->age[i] >= looks) {
			/* (one in use now: after as long again) */
			mp->age[i] = 0;
			if (darwin_sr_idle_free(m))
				freed++;
		}
	}
	VM_OBJECT_WUNLOCK(obj);
	return (freed);
}

static void
darwin_sr_idle_look(struct darwin_sr *sr, int looks)
{
	struct darwin_sr_map *mp;
	vm_pindex_t i, n, next;
	int k;

	sx_slock(&sr->lock);
	n = sr->built ? sr->nmaps : 0;		/* for good, once it is */
	sx_sunlock(&sr->lock);
	for (k = 0; k < (int)n; k++) {
		mp = &sr->maps[k];
		if (mp->object->type != OBJT_VNODE)
			continue;		/* slid data, 43 MB in all */
		if (mp->age == NULL)
			mp->age = malloc(atop(mp->size), M_DARWIN_SR,
			    M_WAITOK | M_ZERO);
		for (i = 0; i < atop(mp->size); i = next) {
			next = MIN(atop(mp->size), atop(rounddown2(mp->start +
			    ptoa(i), L2_SIZE) + L2_SIZE - mp->start));
			darwin_sr_idle_freed += darwin_sr_idle_slot(mp, i,
			    next, looks);
			maybe_yield();
		}
	}
}

static void
darwin_sr_idle(void *arg __unused)
{
	struct darwin_sr *sr, *next;
	int period, secs;

	mtx_lock(&darwin_sr_mtx);
	while (!darwin_sr_idle_stop) {
		/* (loader.conf's isn't checked) */
		secs = MAX(0, MIN(darwin_sr_idle_secs, D_SR_IDLE_MAXSECS));
		period = MAX(1, MIN(secs / D_SR_IDLE_LOOKS, D_SR_IDLE_PERIOD));
		if (msleep(&darwin_sr_idle_secs, &darwin_sr_mtx, 0, "dsridle",
		    secs == 0 ? 0 : period * hz) != EWOULDBLOCK)
			continue;		/* other seconds, or the end */
		/* a held region stays on the list, or is the last we see */
		sr = LIST_FIRST(&darwin_srs);
		darwin_sr_hold(sr);
		while (sr != NULL && !darwin_sr_idle_stop) {
			mtx_unlock(&darwin_sr_mtx);
			darwin_sr_idle_look(sr, howmany(secs, period));
			mtx_lock(&darwin_sr_mtx);
			next = sr->dropped ? NULL : LIST_NEXT(sr, link);
			darwin_sr_hold(next);
			mtx_unlock(&darwin_sr_mtx);
			darwin_sr_rele(sr);
			mtx_lock(&darwin_sr_mtx);
			sr = next;
		}
		if (sr != NULL) {
			mtx_unlock(&darwin_sr_mtx);
			darwin_sr_rele(sr);
			mtx_lock(&darwin_sr_mtx);
		}
	}
	mtx_unlock(&darwin_sr_mtx);
	kproc_exit(0);
}

static int
darwin_sr_idle_sysctl(SYSCTL_HANDLER_ARGS)
{
	int error, v = darwin_sr_idle_secs;

	error = sysctl_handle_int(oidp, &v, 0, req);
	if (error != 0 || req->newptr == NULL)
		return (error);
	if (v < 0 || v > D_SR_IDLE_MAXSECS)
		return (EINVAL);
	mtx_lock(&darwin_sr_mtx);
	darwin_sr_idle_secs = v;
	wakeup(&darwin_sr_idle_secs);
	mtx_unlock(&darwin_sr_mtx);
	return (0);
}
SYSCTL_PROC(_compat_darwin, OID_AUTO, cache_idle_secs,
    CTLTYPE_INT | CTLFLAG_RWTUN | CTLFLAG_NOFETCH | CTLFLAG_MPSAFE, NULL, 0,
    darwin_sr_idle_sysctl, "I",
    "Free pages of the dyld shared cache unused for so many seconds (0: never)");
SYSCTL_ULONG(_compat_darwin, OID_AUTO, cache_idle_freed, CTLFLAG_RD,
    &darwin_sr_idle_freed, 0, "Pages freed for cache_idle_secs");

/* Starts it, with the first region. */
static void
darwin_sr_idle_start(void)
{
	static bool started;
	bool first;
	int error;

	mtx_lock(&darwin_sr_mtx);
	first = !started;
	started = true;
	mtx_unlock(&darwin_sr_mtx);
	if (!first)
		return;
	error = kproc_create(darwin_sr_idle, NULL, &darwin_sr_idle_proc, 0, 0,
	    "darwin_idle");
	if (error != 0) {
		darwin_sr_idle_proc = NULL;
		printf("darwin: unused pages of the shared cache stay: %d\n",
		    error);
	}
}

void
darwin_sr_fini(void)
{

	mtx_lock(&darwin_sr_mtx);
	if (darwin_sr_idle_proc != NULL) {
		darwin_sr_idle_stop = true;
		wakeup(&darwin_sr_idle_secs);
		/* kproc_exit()'s wakeup; it is in the kernel's code by then */
		msleep(darwin_sr_idle_proc, &darwin_sr_mtx, 0, "dsrexit", 0);
	}
	mtx_unlock(&darwin_sr_mtx);
	darwin_sr_drop_all();
}
