/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Darwin process and signal calls: sigprocmask with Darwin's 32-bit sigset_t,
 * abort/terminate_with_payload, proc_info (the flavors in use), and paths as a
 * Darwin process sees them (inside the Darling root). Behavior follows xnu's
 * bsd/kern/{kern_sig,kern_exit,proc_info}.c.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/lock.h>
#include <sys/jail.h>
#include <sys/malloc.h>
#include <sys/mutex.h>
#include <sys/osd.h>
#include <sys/proc.h>
#include <sys/resource.h>
#include <sys/rwlock.h>
#include <sys/sched.h>
#include <sys/signalvar.h>
#include <sys/syscallsubr.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/unistd.h>
#include <sys/wait.h>
#include <sys/vnode.h>

#include <vm/vm.h>
#include <vm/vm_param.h>
#include <vm/pmap.h>
#include <vm/vm_map.h>
#include <vm/vm_object.h>

#include <compat/darwin/darwin.h>

/*
 * A path as a Darwin process sees it: files inside the Darling root lose the
 * root's prefix (/compat/darling/usr/lib/dyld -> /usr/lib/dyld).
 */
const char *
darwin_path_view(const char *path)
{
	size_t n = strlen(darwin_darling_root);

	if (n > 1 && strncmp(path, darwin_darling_root, n) == 0 &&
	    path[n] == '/')
		return (path + n);
	return (path);
}

/* sigprocmask(how, mask, omask): signals 1-32 are numbered as FreeBSD's. */
int
darwin_sigprocmask(struct thread *td, void *argp)
{
	register_t *a = argp;
	sigset_t set, oset;
	uint32_t dset;
	int error;

	if (a[1] != 0) {
		if ((error = copyin((void *)a[1], &dset, sizeof(dset))) != 0)
			return (error);
		SIGEMPTYSET(set);
		set.__bits[0] = dset;
	}
	error = kern_sigprocmask(td, (int)a[0], a[1] != 0 ? &set : NULL,
	    &oset, 0);
	if (error == 0 && a[2] != 0) {
		dset = oset.__bits[0];
		error = copyout(&dset, (void *)a[2], sizeof(dset));
	}
	return (error);
}

static void
darwin_log_reason(struct thread *td, const char *what, uint32_t ns,
    uint64_t code, void *ustr)
{
	char *msg = malloc(1024, M_TEMP, M_WAITOK | M_ZERO);

	if (ustr == NULL || copyinstr(ustr, msg, 1024, NULL) != 0)
		strlcpy(msg, "", 1024);
	darwin_log("darwin: pid %d (%s): %s, namespace %u code %#jx: %s\n",
	    td->td_proc->p_pid, td->td_proc->p_comm, what, ns,
	    (uintmax_t)code, msg);
	free(msg, M_TEMP);
}

/* abort_with_payload(ns, code, payload, size, string, flags): SIGABRT to self. */
int
darwin_abort_with_payload(struct thread *td, void *argp)
{
	register_t *a = argp;
	struct proc *p = td->td_proc;

	darwin_log_reason(td, "abort_with_payload", (uint32_t)a[0],
	    (uint64_t)a[1], (void *)a[4]);
	PROC_LOCK(p);
	tdsignal(td, SIGABRT);
	PROC_UNLOCK(p);
	return (0);
}

/* terminate_with_payload(pid, ns, code, payload, size, string, flags): SIGKILL. */
int
darwin_terminate_with_payload(struct thread *td, void *argp)
{
	register_t *a = argp;
	struct proc *p;
	int error;

	darwin_log_reason(td, "terminate_with_payload", (uint32_t)a[1],
	    (uint64_t)a[2], (void *)a[5]);
	if ((p = pfind((pid_t)a[0])) == NULL)
		return (ESRCH);
	error = p_cansignal(td, p, SIGKILL);
	if (error == 0)
		kern_psignal(p, SIGKILL);
	PROC_UNLOCK(p);
	return (error);
}

/* ---- proc_info(callnum, pid, flavor, arg, buffer, buffersize) ---- */

#define	D_PROC_INFO_CALL_PIDINFO	2
#define	D_PROC_PIDPATHINFO		11
#define	D_PROC_PIDREGIONPATH		31
#define	D_MAXPATHLEN			1024

struct darwin_proc_regionpath {
	uint64_t	prpo_addr;
	uint64_t	prpo_regionlength;
	char		prpo_path[D_MAXPATHLEN];
};

/* The vnode behind the mapping at addr, if any (referenced), and its range. */
static struct vnode *
darwin_region_vnode(struct proc *p, vm_offset_t addr, vm_offset_t *startp,
    vm_offset_t *endp)
{
	vm_map_t map = &p->p_vmspace->vm_map;
	vm_map_entry_t entry;
	vm_object_t obj, lobj, tobj;
	struct vnode *vp = NULL;

	vm_map_lock_read(map);
	if (!vm_map_lookup_entry(map, addr, &entry) ||
	    (entry->eflags & MAP_ENTRY_IS_SUB_MAP) != 0) {
		vm_map_unlock_read(map);
		return (NULL);
	}
	*startp = entry->start;
	*endp = entry->end;
	obj = entry->object.vm_object;
	if (obj != NULL) {
		VM_OBJECT_RLOCK(obj);
		for (lobj = obj; (tobj = lobj->backing_object) != NULL;
		    lobj = tobj) {
			VM_OBJECT_RLOCK(tobj);
			if (lobj != obj)
				VM_OBJECT_RUNLOCK(lobj);
		}
		vp = vm_object_vnode(lobj);
		if (vp != NULL)
			vref(vp);
		if (lobj != obj)
			VM_OBJECT_RUNLOCK(lobj);
		VM_OBJECT_RUNLOCK(obj);
	}
	vm_map_unlock_read(map);
	return (vp);
}

static int
darwin_vnode_path(struct vnode *vp, char *buf, size_t len)
{
	char *path, *freepath;
	int error;

	error = vn_fullpath(vp, &path, &freepath);
	if (error != 0)
		return (error);
	if (strlcpy(buf, darwin_path_view(path), len) >= len)
		error = ENAMETOOLONG;
	free(freepath, M_TEMP);
	return (error);
}

int
darwin_proc_info(struct thread *td, void *argp)
{
	register_t *a = argp;
	int callnum = (int)a[0], pid = (int)a[1], flavor = (int)a[2];
	uint64_t arg = (uint64_t)a[3];
	void *ubuf = (void *)a[4];
	int ubufsize = (int)a[5];
	struct proc *p = td->td_proc;
	struct darwin_proc_regionpath *rp;
	struct vnode *vp;
	vm_offset_t start, end;
	int error;

	/* the caller's own path and regions here, the rest in darwin_procinfo.c */
	if (callnum != D_PROC_INFO_CALL_PIDINFO || pid != p->p_pid ||
	    (flavor != D_PROC_PIDREGIONPATH && flavor != D_PROC_PIDPATHINFO))
		return (darwin_procinfo(td, argp));
	switch (flavor) {
	case D_PROC_PIDREGIONPATH:
		if (ubufsize < (int)sizeof(*rp))
			return (ENOMEM);
		vp = darwin_region_vnode(p, (vm_offset_t)arg, &start, &end);
		if (vp == NULL)
			return (EINVAL);
		rp = malloc(sizeof(*rp), M_TEMP, M_WAITOK | M_ZERO);
		rp->prpo_addr = start;
		rp->prpo_regionlength = end - start;
		error = darwin_vnode_path(vp, rp->prpo_path,
		    sizeof(rp->prpo_path));
		vrele(vp);
		if (error == 0)
			error = copyout(rp, ubuf, sizeof(*rp));
		free(rp, M_TEMP);
		if (error == 0)
			td->td_retval[0] = sizeof(*rp);
		return (error);
	case D_PROC_PIDPATHINFO: {
		char *buf;

		if (p->p_textvp == NULL)
			return (ESRCH);
		buf = malloc(D_MAXPATHLEN, M_TEMP, M_WAITOK | M_ZERO);
		error = darwin_vnode_path(p->p_textvp, buf, D_MAXPATHLEN);
		if (error == 0)
			error = copyout(buf, ubuf, MIN((size_t)ubufsize,
			    strlen(buf) + 1));
		free(buf, M_TEMP);
		return (error);
	}
	default:
		DARWIN_DPRINTF("pid %d: proc_info flavor %d not supported\n",
		    p->p_pid, flavor);
		return (ENOTSUP);
	}
}

/*
 * proc_info_extended_id (545): proc_info for a process named by pid and,
 * with PIF_COMPARE_IDVERSION or PIF_COMPARE_UNIQUEID, its pid version or
 * unique ID; ESRCH when the pid now names another process. libproc's
 * proc_pidpath_audittoken and friends use it, so every XPC peer check by
 * audit token (CoreWiFi's in airportd, for one) depends on it. xnu checks
 * the ID under the same process reference it reads; here the pid is
 * looked up again by proc_info, so a pid reused in between is not caught.
 */
#define	D_PIF_COMPARE_IDVERSION		0x01
#define	D_PIF_COMPARE_UNIQUEID		0x02

int
darwin_proc_info_extended_id(struct thread *td, void *argp)
{
	register_t *a = argp;
	int callnum = (int)a[0], pid = (int)a[1];
	uint32_t flags = (uint32_t)a[3];
	uint64_t ext_id = (uint64_t)a[4];
	register_t pa[6];
	struct proc *p;
	int error;

	if ((flags & (D_PIF_COMPARE_IDVERSION | D_PIF_COMPARE_UNIQUEID)) ==
	    (D_PIF_COMPARE_IDVERSION | D_PIF_COMPARE_UNIQUEID))
		return (EINVAL);
	/* xnu compares only for PROC_INFO_CALL_PIDINFO */
	if (callnum == D_PROC_INFO_CALL_PIDINFO &&
	    (flags & (D_PIF_COMPARE_IDVERSION | D_PIF_COMPARE_UNIQUEID)) != 0) {
		sx_slock(&proctree_lock);
		p = pfind_any(pid);
		sx_sunlock(&proctree_lock);
		if (p == NULL)
			return (ESRCH);
		/* an int in xnu, sign-extended to 64 bits on both sides */
		error = 0;
		if ((flags & D_PIF_COMPARE_IDVERSION) != 0 && ext_id !=
		    (uint64_t)(int64_t)mach_proc_idversion(p))
			error = ESRCH;
		if ((flags & D_PIF_COMPARE_UNIQUEID) != 0 &&
		    ext_id != mach_proc_uniqueid(p))
			error = ESRCH;
		PROC_UNLOCK(p);
		if (error != 0)
			return (error);
	}
	/* proc_info's callnum, pid, flavor, arg, buffer, buffersize */
	pa[0] = a[0];
	pa[1] = a[1];
	pa[2] = a[2];
	pa[3] = a[5];
	pa[4] = a[6];
	pa[5] = a[7];
	return (darwin_proc_info(td, pa));
}

/* ---- fork, vfork ---- */

/*
 * libsystem_kernel's __fork and vfork (disassembled from the installed
 * dylib) tell parent from child by x1: 0 in the parent, nonzero in the
 * child, which then returns 0 itself. FreeBSD's cpu_fork gives the child
 * x0 = x1 = 0, so the child is made stopped, gets x1 = 1, and is started
 * here (as linux_fork does). vfork shares the address space until exec or
 * exit, as xnu's and FreeBSD's do.
 */
static int
darwin_fork_common(struct thread *td, int flags)
{
	struct fork_req fr;
	struct proc *p2;
	struct thread *td2;
	int error;

	bzero(&fr, sizeof(fr));
	fr.fr_flags = flags | RFSTOPPED;
	fr.fr_procp = &p2;
	if ((error = fork1(td, &fr)) != 0)
		return (error);
	td2 = FIRST_THREAD_IN_PROC(p2);
	td2->td_frame->tf_x[0] = 0;
	td2->td_frame->tf_x[1] = 1;
	td->td_retval[0] = p2->p_pid;
	td->td_retval[1] = 0;
	thread_lock(td2);
	TD_SET_CAN_RUN(td2);
	sched_add(td2, SRQ_BORING);
	return (0);
}

int
darwin_fork(struct thread *td, void *args __unused)
{

	return (darwin_fork_common(td, RFFDG | RFPROC));
}

int
darwin_vfork(struct thread *td, void *args __unused)
{

	return (darwin_fork_common(td, RFFDG | RFPROC | RFMEM | RFPPWAIT));
}

/*
 * reboot(howto, msg): never the FreeBSD host's.  In the Apple jail, root's
 * reboot is the jail's: a Mac restarting (or halting, RB_HALT) is the jail
 * restarting (or stopping), the user's choice (2026-12-16).  The request
 * is left in compat.darwin.apple_reboot (1 restart, 2 halt) for the darwin
 * service's guard (system/rc.d/darwin), which stops the jail and, for a
 * restart, starts it again; the caller waits for that, as xnu's reboot
 * does not return.  Everyone else is refused (EPERM; xnu's answer to a
 * non-root caller), Darling's launchd included: it ends its shutdown with
 * it.  With RB_PANIC (launchd's way to stop the system on a fatal error)
 * the message is logged: it says why.
 */
#define	D_RB_HALT	0x08
#define	D_RB_PANIC	0x800

SYSCTL_DECL(_compat_darwin);
static int darwin_apple_reboot;
SYSCTL_INT(_compat_darwin, OID_AUTO, apple_reboot, CTLFLAG_RW,
    &darwin_apple_reboot, 0,
    "The Apple jail's reboot request: 1 restart, 2 halt (the darwin "
    "service's guard acts on it and clears it)");

int
darwin_reboot(struct thread *td, void *argp)
{
	register_t *a = argp;
	char *msg;

	if (jailed(td->td_ucred) && td->td_ucred->cr_uid == 0 &&
	    ((u_long)a[0] & D_RB_PANIC) == 0) {
		darwin_apple_reboot = ((u_long)a[0] & D_RB_HALT) != 0 ? 2 : 1;
		darwin_log("darwin: pid %d (%s): reboot(%#lx): the Apple jail "
		    "%s\n", td->td_proc->p_pid, td->td_proc->p_comm,
		    (u_long)a[0], darwin_apple_reboot == 2 ? "stops" :
		    "restarts");
		/* until the jail goes (its processes are killed) */
		while (tsleep(&darwin_apple_reboot, PPAUSE | PCATCH, "reboot",
		    0) == 0)
			;
		return (EINTR);
	}
	if (((u_long)a[0] & D_RB_PANIC) != 0 && a[1] != 0) {
		msg = malloc(1024, M_TEMP, M_WAITOK | M_ZERO);
		if (copyinstr((void *)a[1], msg, 1024, NULL) != 0)
			msg[0] = '\0';
		darwin_log("darwin: pid %d (%s): reboot(%#lx) refused: %s\n",
		    td->td_proc->p_pid, td->td_proc->p_comm, (u_long)a[0],
		    msg);
		free(msg, M_TEMP);
	} else
		DARWIN_DPRINTF("pid %d (%s): reboot(%#lx) refused\n",
		    td->td_proc->p_pid, td->td_proc->p_comm, (u_long)a[0]);
	return (EPERM);
}

/*
 * system_override(timeout, flags) (454), xnu kern_overrides.c: lifts the
 * system's I/O and CPU throttling (and the like) for a while; launchd
 * calls it as it shuts down and asserts it succeeded.  FreeBSD throttles
 * nothing of the kind, so there is nothing to lift: a root caller's
 * request succeeds and changes nothing (my choice); xnu refuses others
 * (EPERM).
 */
int
darwin_system_override(struct thread *td, void *argp)
{
	register_t *a = argp;

	if (td->td_ucred->cr_uid != 0)
		return (EPERM);
	DARWIN_DPRINTF("pid %d (%s): system_override(%ju, %#jx): nothing to "
	    "override\n", td->td_proc->p_pid, td->td_proc->p_comm,
	    (uintmax_t)a[0], (uintmax_t)a[1]);
	return (0);
}

/* SDK sys/resource.h (private part) */
#define	D_RLIMIT_WAKEUPS_MONITOR	0x1
#define	D_RLIMIT_CPU_USAGE_MONITOR	0x2
#define	D_RLIMIT_THREAD_CPULIMITS	0x3
#define	D_RLIMIT_FOOTPRINT_INTERVAL	0x4
#define	D_FOOTPRINT_INTERVAL_RESET	0x1

/*
 * proc_rlimit_control(pid, flavor, arg) (446), xnu kern_resource.c: the
 * target (-1: the caller; ESRCH) and xnu's permission check (root, or the
 * same user: EACCES), then by flavor.  xnu itself ignores the wakeups
 * monitor.  The CPU usage monitor, per-thread CPU limits and footprint
 * intervals live in xnu's ledgers, which FreeBSD has none of: their
 * arguments are checked as xnu checks them and the request accepted, with
 * nothing enforced (my choice; launchd and others set them up at start and
 * fail on an error).
 */
int
darwin_proc_rlimit_control(struct thread *td, void *argp)
{
	register_t *a = argp;
	pid_t pid = (pid_t)a[0];
	int flavor = (int)a[1];
	uint32_t arg = (uint32_t)a[2], percent;
	struct ucred *my = td->td_ucred;
	struct proc *p;
	uid_t tuid;

	if (pid == -1) {
		p = td->td_proc;
		PROC_LOCK(p);
	} else if ((p = pfind(darwin_apple_pid_in(td, pid))) == NULL)
		return (ESRCH);
	tuid = p->p_ucred->cr_uid;
	PROC_UNLOCK(p);
	if (my->cr_uid != 0 && my->cr_ruid != 0 && my->cr_uid != tuid &&
	    my->cr_ruid != tuid)
		return (EACCES);
	switch (flavor) {
	case D_RLIMIT_WAKEUPS_MONITOR:
	case D_RLIMIT_CPU_USAGE_MONITOR:
		return (0);
	case D_RLIMIT_THREAD_CPULIMITS:
		percent = arg & 0xff;
		if (pid != -1 || percent == 0 || percent >= 100)
			return (EINVAL);
		return (0);
	case D_RLIMIT_FOOTPRINT_INTERVAL:
		return ((arg & D_FOOTPRINT_INTERVAL_RESET) != 0 ? 0 : EINVAL);
	default:
		return (EINVAL);
	}
}

/* xnu bsd/sys/kauth.h */
#define	D_KAUTH_EXTLOOKUP_REGISTER	0
#define	D_KAUTH_EXTLOOKUP_RESULT	0x01
#define	D_KAUTH_EXTLOOKUP_WORKER	0x02
#define	D_KAUTH_EXTLOOKUP_DEREGISTER	0x04
#define	D_KAUTH_GET_CACHE_SIZES		0x08
#define	D_KAUTH_SET_CACHE_SIZES		0x10
#define	D_KAUTH_CLEAR_CACHES		0x20
#define	D_KAUTH_CACHES_MAX_SIZE		10000

/*
 * One identity resolver per jail (my choice: xnu has one for the system;
 * here Darling's opendirectoryd and the Apple root's would take the role
 * from each other).  An entry is freed when its jail starts dying, by its
 * last waiting worker if it has any.
 */
struct darwin_kauth {
	LIST_ENTRY(darwin_kauth) link;
	struct prison	*pr;		/* compared, never followed */
	pid_t		resolver;	/* 0: none */
	u_int		gen;		/* bumped by DEREGISTER */
	u_int		waiters;
	bool		dead;		/* its jail is dying */
	uint32_t	cache[2];	/* group, id */
};
static MALLOC_DEFINE(M_DARWIN_KAUTH, "darwin_kauth", "identitysvc state");
static struct mtx darwin_kauth_mtx;
MTX_SYSINIT(darwin_kauth, &darwin_kauth_mtx, "darwin identitysvc", MTX_DEF);
static LIST_HEAD(, darwin_kauth) darwin_kauths =
    LIST_HEAD_INITIALIZER(darwin_kauths);
static int darwin_kauth_jail_slot;

static struct darwin_kauth *
darwin_kauth_find(struct prison *pr)
{
	struct darwin_kauth *k;

	mtx_assert(&darwin_kauth_mtx, MA_OWNED);
	LIST_FOREACH(k, &darwin_kauths, link)
		if (k->pr == pr && !k->dead)
			return (k);
	return (NULL);
}

static void
darwin_kauth_free(struct darwin_kauth *k)
{

	mtx_assert(&darwin_kauth_mtx, MA_OWNED);
	LIST_REMOVE(k, link);
	free(k, M_DARWIN_KAUTH);
}

/* A jail starts dying: its entry goes, after its waiting workers (EIO). */
static int
darwin_kauth_jail_remove(void *obj, void *data __unused)
{
	struct darwin_kauth *k;

	mtx_lock(&darwin_kauth_mtx);
	if ((k = darwin_kauth_find(obj)) != NULL) {
		k->dead = true;
		k->gen++;
		if (k->waiters == 0)
			darwin_kauth_free(k);
		else
			wakeup(&k->gen);
	}
	mtx_unlock(&darwin_kauth_mtx);
	return (0);
}

void
darwin_identitysvc_init(void)
{
	osd_method_t methods[PR_MAXMETHOD] = {
		[PR_METHOD_REMOVE] = darwin_kauth_jail_remove,
	};

	darwin_kauth_jail_slot = osd_jail_register(NULL, methods);
}

/* Unload: no Darwin process is left, so no worker waits. */
void
darwin_identitysvc_fini(void)
{
	struct darwin_kauth *k;

	osd_jail_deregister(darwin_kauth_jail_slot);
	mtx_lock(&darwin_kauth_mtx);
	while ((k = LIST_FIRST(&darwin_kauths)) != NULL)
		darwin_kauth_free(k);
	mtx_unlock(&darwin_kauth_mtx);
}

/*
 * identitysvc(opcode, message) (293), xnu kern_credential.c: the identity
 * resolver's side of kauth.  opendirectoryd registers (root only), then
 * calls in for work, which in xnu are the kernel's requests to map a
 * user, group or GUID through Directory Services.  FreeBSD never asks, so
 * a worker waits until a signal, or until the resolver deregisters or its
 * jail dies (EIO, as xnu).  A result has no request to complete.  The
 * cache sizes are kept and read back; there are no caches.  xnu also
 * wants an entitlement, which darwin.ko doesn't parse: root stands in.
 * Unimplemented, it was ENOSYS at once, and opendirectoryd's resolver
 * thread spun on it.
 */
int
darwin_identitysvc(struct thread *td, void *argp)
{
	register_t *a = argp;
	int opcode = (int)a[0], error = 0;
	void *message = (void *)a[1];
	struct prison *pr = td->td_ucred->cr_prison;
	struct darwin_kauth *k, *nk;
	uint32_t sz[2];
	pid_t pid = td->td_proc->p_pid;
	u_int gen;

	if (td->td_ucred->cr_uid != 0)
		return (EPERM);
	if (opcode == D_KAUTH_EXTLOOKUP_REGISTER) {
		nk = malloc(sizeof(*nk), M_DARWIN_KAUTH, M_WAITOK | M_ZERO);
		nk->pr = pr;
		nk->cache[0] = nk->cache[1] = 100;
		mtx_lock(&darwin_kauth_mtx);
		if ((k = darwin_kauth_find(pr)) == NULL) {
			k = nk;
			nk = NULL;
			LIST_INSERT_HEAD(&darwin_kauths, k, link);
		}
		k->resolver = pid;
		mtx_unlock(&darwin_kauth_mtx);
		free(nk, M_DARWIN_KAUTH);
		return (0);
	}
	if (opcode == D_KAUTH_SET_CACHE_SIZES) {
		if ((error = copyin(message, sz, sizeof(sz))) != 0)
			return (error);
		if (sz[0] > D_KAUTH_CACHES_MAX_SIZE ||
		    sz[1] > D_KAUTH_CACHES_MAX_SIZE)
			return (EINVAL);
	}
	mtx_lock(&darwin_kauth_mtx);
	if ((k = darwin_kauth_find(pr)) == NULL || k->resolver != pid) {
		mtx_unlock(&darwin_kauth_mtx);
		return (EPERM);
	}
	switch (opcode) {
	case D_KAUTH_GET_CACHE_SIZES:
		memcpy(sz, k->cache, sizeof(sz));
		mtx_unlock(&darwin_kauth_mtx);
		return (copyout(sz, message, sizeof(sz)));
	case D_KAUTH_SET_CACHE_SIZES:
		memcpy(k->cache, sz, sizeof(sz));
		mtx_unlock(&darwin_kauth_mtx);
		return (0);
	case D_KAUTH_CLEAR_CACHES:
		mtx_unlock(&darwin_kauth_mtx);
		return (0);
	case D_KAUTH_EXTLOOKUP_DEREGISTER:
		k->resolver = 0;
		k->gen++;
		wakeup(&k->gen);
		mtx_unlock(&darwin_kauth_mtx);
		return (0);
	}
	/* RESULT, WORKER, or both: there is never a request */
	if ((opcode & D_KAUTH_EXTLOOKUP_WORKER) == 0) {
		mtx_unlock(&darwin_kauth_mtx);
		return (0);
	}
	gen = k->gen;
	k->waiters++;
	while (error == 0 && gen == k->gen)
		error = msleep(&k->gen, &darwin_kauth_mtx, PCATCH, "kauthwk",
		    0);
	if (--k->waiters == 0 && k->dead)
		darwin_kauth_free(k);
	mtx_unlock(&darwin_kauth_mtx);
	return (error != 0 ? error : EIO);
}

/* xnu bsd/sys/persona.h */
#define	D_PERSONA_OP_ALLOC	1
#define	D_PERSONA_OP_PALLOC	2
#define	D_PERSONA_OP_DEALLOC	3
#define	D_PERSONA_OP_GET	4
#define	D_PERSONA_OP_INFO	5
#define	D_PERSONA_OP_PIDINFO	6
#define	D_PERSONA_OP_FIND	7
#define	D_PERSONA_OP_GETPATH	8
#define	D_PERSONA_OP_FIND_BY_TYPE 9
#define	D_PERSONA_INFO_V1	1
#define	D_PERSONA_INFO_V2	2

/*
 * persona(op, flags, info, id, idlen, path) (494), xnu sys_persona.c, as
 * on a Mac where no persona was made: the caller has none and no process
 * has one (ESRCH), a search finds none (0 found), and making one needs an
 * entitlement darwin.ko doesn't grant (EPERM).  Unimplemented it was
 * ENOSYS, and logd took each of its clients for an error ("Failed to get
 * persona ... Function not implemented") and asked logd_helper.
 */
int
darwin_persona(struct thread *td, void *argp)
{
	register_t *a = argp;
	uint32_t op = (uint32_t)a[0], ver;
	void *info = (void *)a[2], *idp = (void *)a[3], *idlenp = (void *)a[4];
	uint64_t idlen = 0;
	pid_t pid;
	int error;

	switch (op) {
	case D_PERSONA_OP_ALLOC:
	case D_PERSONA_OP_PALLOC:
	case D_PERSONA_OP_DEALLOC:
		return (EPERM);
	case D_PERSONA_OP_GET:
	case D_PERSONA_OP_GETPATH:
		return (ESRCH);
	case D_PERSONA_OP_INFO:
		if ((error = copyin(idp, &pid, sizeof(pid))) != 0)
			return (error);
		return (ESRCH);
	case D_PERSONA_OP_PIDINFO:
		if ((error = copyin(idp, &pid, sizeof(pid))) != 0)
			return (error);
		if (td->td_ucred->cr_uid != 0 &&
		    pid != darwin_apple_pid(td->td_proc))
			return (EPERM);
		return (ESRCH);		/* there or not, no persona */
	case D_PERSONA_OP_FIND:
	case D_PERSONA_OP_FIND_BY_TYPE:
		if ((error = copyin(idlenp, &idlen, sizeof(idlen))) != 0)
			return (error);
		if ((error = copyin(info, &ver, sizeof(ver))) == 0 &&
		    ver != D_PERSONA_INFO_V1 && ver != D_PERSONA_INFO_V2)
			error = EINVAL;
		idlen = 0;
		(void)copyout(&idlen, idlenp, sizeof(idlen));
		return (error);
	default:
		return (ENOSYS);
	}
}

/* xnu bsd/sys/resource.h, resource_private.h */
#define	D_IOPOL_CMD_GET		1
#define	D_IOPOL_CMD_SET		2
#define	D_IOPOL_TYPE_DISK	0
#define	D_IOPOL_SCOPE_PROCESS	0
#define	D_IOPOL_SCOPE_THREAD	1
#define	D_IOPOL_SCOPE_DARWIN_BG	2
#define	D_IOPOL_DEFAULT		0
#define	D_IOPOL_IMPORTANT	1
#define	D_IOPOL_PASSIVE		2
#define	D_IOPOL_THROTTLE	3
#define	D_IOPOL_UTILITY		4
#define	D_IOPOL_STANDARD	5

struct d_iopol_param {		/* xnu struct _iopol_param_t */
	int	iop_scope;
	int	iop_iotype;
	int	iop_policy;
};

/*
 * The VFS policy types, as xnu's iopolicysys_vfs_*() take them: the
 * highest policy, whether the thread scope is allowed, whether setting
 * needs root or an entitlement (root or a platform binary here: darwin.ko
 * doesn't parse entitlements), whether only "on" can be set and never cleared, and
 * whether any non-zero policy means "on".
 */
#define	IOPF_THREAD	0x01
#define	IOPF_PRIV	0x02
#define	IOPF_ONCE	0x04
#define	IOPF_ANY	0x08
static const struct {
	uint8_t	max;		/* 0: not a VFS type */
	uint8_t	flags;
} d_iopol_vfs[D_IOPOL_SLOT_BG] = {
	[1] = { 1, IOPF_PRIV },			/* HFS_CASE_SENSITIVITY */
	[2] = { 1, IOPF_THREAD },		/* ATIME_UPDATES */
	[3] = { 2, IOPF_THREAD },		/* MATERIALIZE_DATALESS_FILES */
	[4] = { 1, IOPF_PRIV },			/* STATFS_NO_DATA_VOLUME */
	[5] = { 1, 0 },				/* TRIGGER_RESOLVE */
	[6] = { 1, IOPF_PRIV },			/* IGNORE_CONTENT_PROTECTION */
	[7] = { 1, IOPF_THREAD | IOPF_PRIV | IOPF_ANY }, /* IGNORE_PERMISSIONS */
	[8] = { 2, IOPF_THREAD | IOPF_PRIV },	/* SKIP_MTIME_UPDATE */
	[9] = { 1, IOPF_PRIV },			/* ALLOW_LOW_SPACE_WRITES */
	[10] = { 1, IOPF_PRIV | IOPF_ONCE },	/* DISALLOW_RW_FOR_O_EVTONLY */
	[11] = { 1, IOPF_ONCE },		/* ALTLINK */
	[12] = { 1, IOPF_ONCE },		/* NOCACHE_WRITE_FS_BLKSIZE */
	[13] = { 1, IOPF_THREAD | IOPF_PRIV },	/* SUPPORT_LONG_PATHS */
	[14] = { 1, IOPF_THREAD | IOPF_PRIV },	/* ENTITLED_RESERVE_ACCESS */
};

/*
 * The disk policy, as xnu's iopolicysys_disk(): process, thread or (macOS
 * only) DARWIN_BG scope.  xnu keeps a throttle tier, so IMPORTANT (and
 * DEFAULT, which sets it) read back as DEFAULT, and an unset DARWIN_BG
 * policy as UTILITY, its default tier.  xnu strips a thread's QoS when it
 * gets a non-passive policy (EIDRM, returning -2); darwin.ko keeps no
 * thread QoS to strip.
 */
static int
d_iopol_disk(struct thread *td, int cmd, struct d_iopol_param *ip)
{
	int slot = D_IOPOL_TYPE_DISK, policy = ip->iop_policy;
	lwpid_t tid = 0;

	switch (ip->iop_scope) {
	case D_IOPOL_SCOPE_PROCESS:
		break;
	case D_IOPOL_SCOPE_THREAD:
		tid = td->td_tid;
		break;
	case D_IOPOL_SCOPE_DARWIN_BG:
		slot = D_IOPOL_SLOT_BG;
		break;
	default:
		return (EINVAL);
	}
	if (cmd == D_IOPOL_CMD_GET) {
		policy = darwin_pdata_iopol(td->td_proc, tid, slot, -1);
		if (slot == D_IOPOL_SLOT_BG && policy == D_IOPOL_DEFAULT)
			policy = D_IOPOL_UTILITY;
		ip->iop_policy = policy;
		return (0);
	}
	switch (policy) {
	case D_IOPOL_DEFAULT:
		policy = slot == D_IOPOL_SLOT_BG ? D_IOPOL_UTILITY :
		    D_IOPOL_DEFAULT;
		break;
	case D_IOPOL_UTILITY:
	case D_IOPOL_THROTTLE:
		break;
	case D_IOPOL_IMPORTANT:
	case D_IOPOL_STANDARD:
	case D_IOPOL_PASSIVE:
		if (slot == D_IOPOL_SLOT_BG)
			return (EINVAL);
		if (policy == D_IOPOL_IMPORTANT)
			policy = D_IOPOL_DEFAULT;	/* tier 0 */
		break;
	default:
		return (EINVAL);
	}
	darwin_pdata_iopol(td->td_proc, tid, slot, policy);
	return (0);
}

static int
d_iopol_vfs_cmd(struct thread *td, int cmd, int type,
    struct d_iopol_param *ip)
{
	int flags = d_iopol_vfs[type].flags, policy = ip->iop_policy;
	lwpid_t tid = 0;

	switch (ip->iop_scope) {
	case D_IOPOL_SCOPE_PROCESS:
		break;
	case D_IOPOL_SCOPE_THREAD:
		if ((flags & IOPF_THREAD) == 0)
			return (EINVAL);
		tid = td->td_tid;
		break;
	default:
		return (EINVAL);
	}
	if (cmd == D_IOPOL_CMD_GET) {
		ip->iop_policy = darwin_pdata_iopol(td->td_proc, tid, type, -1);
		return (0);
	}
	if ((flags & IOPF_ANY) != 0)
		policy = policy != 0;
	if (policy < 0 || policy > d_iopol_vfs[type].max)
		return (EINVAL);
	if ((flags & IOPF_ONCE) != 0 && policy != d_iopol_vfs[type].max)
		return (EINVAL);
	/*
	 * A platform binary stands for the entitlement, like root (my
	 * choice): UserEventAgent runs as the logged-in user and aborts
	 * when it can't allow itself low-space writes.
	 */
	if ((flags & IOPF_PRIV) != 0 && td->td_ucred->cr_uid != 0 &&
	    !darwin_cs_platform(td->td_proc))
		return (EPERM);
	darwin_pdata_iopol(td->td_proc, tid, type, policy);
	return (0);
}

/*
 * iopolicysys(cmd, arg) (322), xnu kern_resource.c: get or set an I/O
 * policy of the process or the calling thread.  FreeBSD has no I/O tiers
 * and none of the VFS behaviors, so a policy is checked as xnu checks it,
 * kept, and read back; it changes nothing (my choice: xpcproxy asserts that
 * setiopolicy_np succeeds for a service with LowPriorityIO).
 */
int
darwin_iopolicysys(struct thread *td, void *argp)
{
	register_t *a = argp;
	int cmd = (int)a[0], type, error;
	struct d_iopol_param ip;

	if ((error = copyin((void *)a[1], &ip, sizeof(ip))) != 0)
		return (error);
	if (cmd != D_IOPOL_CMD_GET && cmd != D_IOPOL_CMD_SET)
		return (EINVAL);
	type = ip.iop_iotype;
	if (type == D_IOPOL_TYPE_DISK)
		error = d_iopol_disk(td, cmd, &ip);
	else if (type > 0 && type < D_IOPOL_SLOT_BG &&
	    d_iopol_vfs[type].max != 0)
		error = d_iopol_vfs_cmd(td, cmd, type, &ip);
	else
		error = EINVAL;
	if (error == 0 && cmd == D_IOPOL_CMD_GET)
		error = copyout(&ip, (void *)a[1], sizeof(ip));
	return (error);
}

/* SDK sys/ptrace.h */
#define	D_PT_DENY_ATTACH	31

/*
 * ptrace(req, pid, addr, data). Only PT_DENY_ATTACH, as xnu mach_process.c:
 * a traced caller exits with W_EXITCODE(ENOTSUP, 0); otherwise the process
 * can no longer be attached (xnu P_LNOATTACH, here FreeBSD's P2_NOTRACE,
 * what procctl PROC_TRACE_CTL_DISABLE sets; like P_LNOATTACH it outlives
 * exec). The other requests (debuggers' part) are refused with ENOTSUP
 * and logged, my choice: no Darwin debugger runs here.
 */
int
darwin_ptrace(struct thread *td, void *argp)
{
	register_t *a = argp;
	struct proc *p = td->td_proc;

	if ((int)a[0] != D_PT_DENY_ATTACH) {
		DARWIN_DPRINTF("pid %d (%s): ptrace(%d) not translated\n",
		    p->p_pid, p->p_comm, (int)a[0]);
		return (ENOTSUP);
	}
	PROC_LOCK(p);
	if ((p->p_flag & P_TRACED) != 0) {
		PROC_UNLOCK(p);
		exit1(td, ENOTSUP, 0);
		/* NOTREACHED */
	}
	p->p_flag2 |= P2_NOTRACE;
	PROC_UNLOCK(p);
	return (0);
}

/* ---- wait4, getrusage ---- */

/* SDK sys/wait.h */
#define	D_WNOHANG	0x01
#define	D_WUNTRACED	0x02
#define	D_WCONTINUED	0x10

/* SDK sys/resource.h: FreeBSD's field order, with Darwin's timeval */
struct darwin_rusage {
	struct darwin_timeval ru_utime;
	struct darwin_timeval ru_stime;
	int64_t		ru_long[14];	/* ru_maxrss .. ru_nivcsw */
};
CTASSERT(sizeof(struct darwin_rusage) == 144);

static int
darwin_rusage_out(const struct rusage *ru, void *uaddr)
{
	struct darwin_rusage dru;

	memset(&dru, 0, sizeof(dru));
	darwin_timeval_out(&ru->ru_utime, &dru.ru_utime);
	darwin_timeval_out(&ru->ru_stime, &dru.ru_stime);
	memcpy(dru.ru_long, &ru->ru_maxrss, sizeof(dru.ru_long));
	/* xnu's ru_maxrss is bytes (resident_size_max), FreeBSD's KiB. */
	dru.ru_long[0] = ru->ru_maxrss * 1024;
	return (copyout(&dru, uaddr, sizeof(dru)));
}

/*
 * wait4(pid, status, options, rusage), wait4_nocancel. xnu's wait4 acts on
 * WNOHANG, WUNTRACED and WCONTINUED and ignores other bits (kern_exit.c);
 * FreeBSD's would refuse them. A continued child is W_STOPCODE(SIGCONT)
 * (0x137f) on Darwin, 0x13 on FreeBSD; the other encodings are the same.
 */
int
darwin_wait4(struct thread *td, void *argp)
{
	register_t *a = argp;
	struct rusage ru;
	int error, opts, status;

	opts = ((int)a[2] & D_WNOHANG ? WNOHANG : 0) |
	    ((int)a[2] & D_WUNTRACED ? WUNTRACED : 0) |
	    ((int)a[2] & D_WCONTINUED ? WCONTINUED : 0);
	status = 0;
	error = kern_wait(td, (pid_t)a[0], &status, opts,
	    a[3] != 0 ? &ru : NULL);
	if (error != 0 || td->td_retval[0] == 0)
		return (error);
	if (status == 0x13)
		status = 0x13 << 8 | 0177;
	if (a[1] != 0)
		error = copyout(&status, (void *)a[1], sizeof(status));
	if (error == 0 && a[3] != 0)
		error = darwin_rusage_out(&ru, (void *)a[3]);
	return (error);
}

/*
 * waitid(idtype, id, infop, options), waitid_nocancel, as xnu-7195's
 * waitid_nocancel: Darwin's option bits (WNOHANG 1, WEXITED 4, WSTOPPED 8,
 * WCONTINUED 0x10, WNOWAIT 0x20; none, or any other, is EINVAL), idtypes
 * P_ALL 0, P_PID 1, P_PGID 2, a return of 0 (not the pid), and infop left
 * alone when WNOHANG finds nothing. Darwin's siginfo_t matches FreeBSD's
 * up to si_value; si_band and the padding are 0 for a child's state.
 */
struct darwin_siginfo {			/* FreeBSD's si_band is a macro */
	int32_t		dsi_signo;
	int32_t		dsi_errno;
	int32_t		dsi_code;
	int32_t		dsi_pid;
	uint32_t	dsi_uid;
	int32_t		dsi_status;
	uint64_t	dsi_addr;
	uint64_t	dsi_value;
	int64_t		dsi_band;
	uint64_t	dsi_pad[7];
};
CTASSERT(sizeof(struct darwin_siginfo) == 104);

int
darwin_waitid(struct thread *td, void *argp)
{
	register_t *a = argp;
	struct darwin_siginfo ds;
	siginfo_t si;
	idtype_t idtype;
	int dopts = (int)a[3], opts, status, error;

	if (dopts == 0 || (dopts & ~(0x01 | 0x04 | 0x08 | 0x10 | 0x20)) != 0)
		return (EINVAL);
	switch ((int)a[0]) {
	case 0:
		idtype = P_ALL;
		break;
	case 1:
		idtype = P_PID;
		break;
	case 2:
		idtype = P_PGID;
		break;
	default:
		return (EINVAL);
	}
	if (idtype != P_ALL && (int)a[1] < 0)
		return (EINVAL);
	opts = (dopts & 0x01 ? WNOHANG : 0) | (dopts & 0x04 ? WEXITED : 0) |
	    (dopts & 0x08 ? WSTOPPED : 0) | (dopts & 0x10 ? WCONTINUED : 0) |
	    (dopts & 0x20 ? WNOWAIT : 0);
	memset(&si, 0, sizeof(si));
	error = kern_wait6(td, idtype, (id_t)(int)a[1], &status, opts, NULL,
	    &si);
	if (error != 0)
		return (error);
	if (td->td_retval[0] != 0 && a[2] != 0) {
		memset(&ds, 0, sizeof(ds));
		ds.dsi_signo = si.si_signo;
		ds.dsi_errno = si.si_errno;
		ds.dsi_code = si.si_code;
		ds.dsi_pid = si.si_pid;
		ds.dsi_uid = si.si_uid;
		ds.dsi_status = si.si_status;
		ds.dsi_addr = (uintptr_t)si.si_addr;
		ds.dsi_value = (uintptr_t)si.si_value.sival_ptr;
		error = copyout(&ds, (void *)a[2], sizeof(ds));
	}
	td->td_retval[0] = 0;
	return (error);
}

/* getrusage(who, rusage) */
int
darwin_getrusage(struct thread *td, void *argp)
{
	register_t *a = argp;
	struct rusage ru;
	int error;

	error = kern_getrusage(td, (int)a[0], &ru);
	if (error != 0)
		return (error);
	/*
	 * xnu keeps the exact peak; FreeBSD samples it at statclock ticks, so
	 * a short-lived process can read 0. Raise RUSAGE_SELF's to at least
	 * the resident size now, computed as statclock does (KiB).
	 */
	if ((int)a[0] == RUSAGE_SELF) {
		long rss;

		rss = vmspace_resident_count(td->td_proc->p_vmspace) *
		    (PAGE_SIZE / 1024);
		if (ru.ru_maxrss < rss)
			ru.ru_maxrss = rss;
	}
	error = darwin_rusage_out(&ru, (void *)a[1]);
	return (error);
}

/* ---- signals with Darwin's 32-bit sigset_t ---- */

/* sigpending(set) */
int
darwin_sigpending(struct thread *td, void *argp)
{
	register_t *a = argp;
	struct proc *p = td->td_proc;
	sigset_t pending;
	uint32_t dset;

	PROC_LOCK(p);
	pending = p->p_sigqueue.sq_signals;
	SIGSETOR(pending, td->td_sigqueue.sq_signals);
	PROC_UNLOCK(p);
	dset = pending.__bits[0];
	return (copyout(&dset, (void *)a[0], sizeof(dset)));
}

/* sigsuspend(mask), sigsuspend_nocancel: the mask is passed by value. */
int
darwin_sigsuspend(struct thread *td, void *argp)
{
	register_t *a = argp;
	sigset_t set;

	SIGEMPTYSET(set);
	set.__bits[0] = (uint32_t)a[0];
	return (kern_sigsuspend(td, set));
}

/* ---- interval timers (ITIMER_REAL/VIRTUAL/PROF are 0, 1, 2 on both) ---- */

static int
darwin_itimerval_out(const struct itimerval *itv, void *uaddr)
{
	struct darwin_timeval dtv[2];

	darwin_timeval_out(&itv->it_interval, &dtv[0]);
	darwin_timeval_out(&itv->it_value, &dtv[1]);
	return (copyout(dtv, uaddr, sizeof(dtv)));
}

/* setitimer(which, itv, oitv) */
int
darwin_setitimer(struct thread *td, void *argp)
{
	register_t *a = argp;
	struct itimerval itv, oitv;
	int error;

	if (a[1] == 0) {
		/* xnu (kern_time.c): a NULL new value only reads the old one */
		error = kern_getitimer(td, (u_int)a[0], &oitv);
	} else {
		error = darwin_timeval_in((void *)a[1], &itv.it_interval);
		if (error == 0)
			error = darwin_timeval_in(
			    (const struct darwin_timeval *)a[1] + 1,
			    &itv.it_value);
		if (error == 0)
			error = kern_setitimer(td, (u_int)a[0], &itv, &oitv);
	}
	if (error == 0 && a[2] != 0)
		error = darwin_itimerval_out(&oitv, (void *)a[2]);
	return (error);
}

/* getitimer(which, itv) */
int
darwin_getitimer(struct thread *td, void *argp)
{
	register_t *a = argp;
	struct itimerval itv;
	int error;

	error = kern_getitimer(td, (u_int)a[0], &itv);
	if (error == 0)
		error = darwin_itimerval_out(&itv, (void *)a[1]);
	return (error);
}
