/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * The Apple root (docs/darwin.md, "Darling and Apple"): Apple's own
 * userland, which its programs enter with a chroot to
 * compat.darwin.apple_root (/compat/apple).  Its launchd insists on being
 * process 1 ("launchd cannot be run directly"), so inside the Apple root,
 * and only there, process 1 is Apple's launchd:
 *
 *  - a Darwin process is in the Apple root when, at exec, its root
 *    directory is compat.darwin.apple_root; fork passes that on
 *    (darwin_pthread.c keeps it with the rest of the process's state);
 *  - there, an exec of /sbin/launchd makes the process the Apple root's
 *    launchd, as xnu's bsd_init starts its init by that path.  There is
 *    one: while it lives, another exec of /sbin/launchd there fails with
 *    EBUSY.  The role ends when the process exits;
 *  - the launchd's getpid is 1, and so is the pid in its audit tokens
 *    (mach.ko asks darwin_apple_pid()); its getppid is 0 (xnu's process 1
 *    has no parent); its children's getppid is 1; kill(1, ...) from the Apple
 *    root signals it, and kill(-1, ...) reaches only the Apple root's
 *    processes.
 *
 * An arm64e image there uses the shared region (darwin_shared_region.c);
 * any other gets DYLD_SHARED_REGION=private unless it names a mode
 * (darwin_apple_exec_env()).
 *
 * Everywhere else (the Darling root, FreeBSD) process 1 stays FreeBSD's
 * init.  The launchd's real process ID is what FreeBSD shows (ps, top), and
 * compat.darwin.apple_launchd.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/filedesc.h>
#include <sys/imgact.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/mutex.h>
#include <sys/proc.h>
#include <sys/signalvar.h>
#include <sys/sx.h>
#include <sys/sysctl.h>
#include <sys/syscallsubr.h>
#include <sys/vnode.h>

#include <machine/atomic.h>

#include <compat/darwin/darwin.h>

#define	D_LAUNCHD_PATH	"/sbin/launchd"

static char darwin_apple_root[MAXPATHLEN] = "/compat/apple";
SYSCTL_DECL(_compat_darwin);
SYSCTL_STRING(_compat_darwin, OID_AUTO, apple_root, CTLFLAG_RWTUN,
    darwin_apple_root, sizeof(darwin_apple_root),
    "The Apple root: Apple's userland, which its programs are chrooted to");

/* The Apple root's launchd: its process, NULL when there is none. */
static struct proc *darwin_apple_launchd_proc;
static pid_t darwin_apple_launchd_pid;
static struct mtx darwin_apple_mtx;
MTX_SYSINIT(darwin_apple_mtx, &darwin_apple_mtx, "darwin apple root", MTX_DEF);

/* The Apple root's launchd, as a real process ID; 0 when there is none. */
static pid_t
darwin_apple_launchd(void)
{
	pid_t pid;

	mtx_lock(&darwin_apple_mtx);
	pid = darwin_apple_launchd_proc != NULL ? darwin_apple_launchd_pid : 0;
	mtx_unlock(&darwin_apple_mtx);
	return (pid);
}

static int
darwin_apple_launchd_sysctl(SYSCTL_HANDLER_ARGS)
{
	int pid = darwin_apple_launchd();

	return (sysctl_handle_int(oidp, &pid, 0, req));
}
SYSCTL_PROC(_compat_darwin, OID_AUTO, apple_launchd,
    CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_MPSAFE, NULL, 0,
    darwin_apple_launchd_sysctl, "I",
    "The Apple root's launchd (its real process ID; 0 for none)");

/*
 * Whether td's root directory is the Apple root (at exec, before the
 * image's slice is picked; the image's vnode must not be locked).
 */
bool
darwin_apple_root_is(struct thread *td)
{
	struct pwd *pwd;
	char *path, *freepath;
	size_t len;
	bool apple = false;

	pwd = pwd_hold(td);
	if (pwd->pwd_rdir != NULL && pwd->pwd_rdir != rootvnode &&
	    vn_fullpath_global(pwd->pwd_rdir, &path, &freepath) == 0) {
		len = strlen(darwin_apple_root);
		while (len > 1 && darwin_apple_root[len - 1] == '/')
			len--;
		apple = strncmp(path, darwin_apple_root, len) == 0 &&
		    path[len] == '\0';
		free(freepath, M_TEMP);
	}
	pwd_drop(pwd);
	return (apple);
}

/*
 * The image activator, before the point of no return, for an image in the
 * Apple root or not (apple, from darwin_apple_root_is()): the launchd role
 * for /sbin/launchd there (EBUSY: the Apple root has a live launchd
 * already).
 */
int
darwin_apple_exec(struct image_params *imgp, bool apple)
{
	struct proc *p = imgp->proc;
	const char *path;
	int error = 0;

	path = imgp->execpath != NULL ? imgp->execpath : imgp->args->fname;
	mtx_lock(&darwin_apple_mtx);
	if (apple && path != NULL && strcmp(path, D_LAUNCHD_PATH) == 0) {
		if (darwin_apple_launchd_proc != NULL &&
		    darwin_apple_launchd_proc != p)
			error = EBUSY;
		else {
			darwin_apple_launchd_proc = p;
			darwin_apple_launchd_pid = p->p_pid;
		}
	} else if (darwin_apple_launchd_proc == p)
		darwin_apple_launchd_proc = NULL;	/* became something else */
	mtx_unlock(&darwin_apple_mtx);
	if (error != 0)
		darwin_log("darwin: pid %d: %s refused: the Apple root has a "
		    "launchd (pid %d)\n", p->p_pid, D_LAUNCHD_PATH,
		    darwin_apple_launchd_pid);
	return (error);
}

/*
 * dyld maps the shared cache into the process itself only when the
 * environment says DYLD_SHARED_REGION=private; otherwise it wants xnu's
 * shared region (shared_region_check_np, shared_region_map_and_slide_2_np),
 * which darwin.ko has for arm64e images only (darwin_shared_region.c: the
 * cache is arm64e, and the region's pointers are signed).  launchd starts
 * its programs with a clean environment, so any other exec in the Apple
 * root without the variable gets it (my choice; an exec that names
 * another mode keeps its own).  Darling's root doesn't use Apple's cache.
 */
#define	D_SHARED_REGION_VAR	"DYLD_SHARED_REGION="

void
darwin_apple_exec_env(struct image_params *imgp)
{
	struct image_args *args = imgp->args;
	const char *s = exec_args_get_begin_envv(args);
	int i;

	for (i = 0; s != NULL && i < args->envc; i++) {
		if (strncmp(s, D_SHARED_REGION_VAR,
		    sizeof(D_SHARED_REGION_VAR) - 1) == 0)
			return;
		s += strlen(s) + 1;
	}
	(void)exec_args_add_env(args, D_SHARED_REGION_VAR "private",
	    UIO_SYSSPACE);
}

/*
 * compat.darwin.apple_env: environment variables for particular programs in
 * the Apple root, set by the darwin service: lines "PATH VAR=value", PATH
 * as the root sees it (it may have spaces: it ends at the last space
 * before the first '=').  launchd starts its daemons with only what their
 * (sealed) plists say, and some settings exist only as variables:
 * bluetoothd's HCI transport (BT_HCI_TRANSPORT) for the host's controller.
 * A variable the exec already has is left alone.
 */
static char darwin_apple_env[1024];
static struct sx darwin_apple_env_sx;
SX_SYSINIT(darwin_apple_env_sx, &darwin_apple_env_sx, "darwin apple env");

static int
darwin_apple_env_sysctl(SYSCTL_HANDLER_ARGS)
{
	int error;

	sx_xlock(&darwin_apple_env_sx);
	error = sysctl_handle_string(oidp, darwin_apple_env,
	    sizeof(darwin_apple_env), req);
	sx_xunlock(&darwin_apple_env_sx);
	return (error);
}
SYSCTL_PROC(_compat_darwin, OID_AUTO, apple_env,
    CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_MPSAFE, NULL, 0,
    darwin_apple_env_sysctl, "A",
    "Environment for programs in the Apple root: lines \"PATH VAR=value\"");

/* Whether the exec's environment has the variable of assignment a. */
static bool
darwin_exec_has_var(struct image_args *args, const char *a)
{
	const char *s = exec_args_get_begin_envv(args);
	size_t n = strcspn(a, "=") + 1;
	int i;

	for (i = 0; s != NULL && i < args->envc; i++) {
		if (strncmp(s, a, n) == 0)
			return (true);
		s += strlen(s) + 1;
	}
	return (false);
}

void
darwin_apple_exec_vars(struct image_params *imgp)
{
	const char *path;
	char *buf, *line, *next, *sp;

	path = imgp->execpath != NULL ? imgp->execpath : imgp->args->fname;
	if (path == NULL)
		return;
	buf = malloc(sizeof(darwin_apple_env), M_TEMP, M_WAITOK);
	sx_slock(&darwin_apple_env_sx);
	strlcpy(buf, darwin_apple_env, sizeof(darwin_apple_env));
	sx_sunlock(&darwin_apple_env_sx);
	for (line = buf; line != NULL && *line != '\0'; line = next) {
		char *eq;

		if ((next = strchr(line, '\n')) != NULL)
			*next++ = '\0';
		/* the path may have spaces: it ends at the last one before '=' */
		if ((eq = strchr(line, '=')) == NULL)
			continue;
		for (sp = eq; sp > line && *sp != ' '; sp--)
			;
		if (sp == line)
			continue;
		*sp++ = '\0';
		if (strcmp(line, path) != 0 || strchr(sp, '=') == NULL ||
		    darwin_exec_has_var(imgp->args, sp))
			continue;
		if (exec_args_add_env(imgp->args, sp, UIO_SYSSPACE) != 0)
			darwin_log("darwin: %s: no room for %s\n", path, sp);
	}
	free(buf, M_TEMP);
}

/* Process exit: the launchd role ends with its process. */
void
darwin_apple_exit(struct proc *p)
{

	mtx_lock(&darwin_apple_mtx);
	if (darwin_apple_launchd_proc == p)
		darwin_apple_launchd_proc = NULL;
	mtx_unlock(&darwin_apple_mtx);
}

/*
 * p's process ID as Darwin programs see it: 1 for the Apple root's launchd,
 * the real one for every other.  Also mach.ko's hook for the pid in audit
 * tokens (libxpc checks its own token's against getpid()), so it is called
 * for every message sent: one pointer read, no lock (a launchd that is
 * just exiting or starting may be seen either way).
 */
pid_t
darwin_apple_pid(struct proc *p)
{

	return (p == atomic_load_ptr(&darwin_apple_launchd_proc) ? 1 :
	    p->p_pid);
}

/*
 * A process ID a Darwin program passed, as a real one: process 1 from the
 * Apple root is its launchd (when it has one); anything else is as given.
 */
pid_t
darwin_apple_pid_in(struct thread *td, pid_t pid)
{
	pid_t launchd;

	if (pid == 1 && darwin_proc_apple(td->td_proc) &&
	    (launchd = darwin_apple_launchd()) != 0)
		return (launchd);
	return (pid);
}

/* getpid (20) */
int
darwin_getpid(struct thread *td, void *argp __unused)
{

	td->td_retval[0] = darwin_apple_pid(td->td_proc);
	return (0);
}

/* getppid (39) */
int
darwin_getppid(struct thread *td, void *argp __unused)
{
	struct proc *p = td->td_proc;
	pid_t ppid = kern_getppid(td), launchd;

	if (darwin_proc_apple(p) && (launchd = darwin_apple_launchd()) != 0) {
		if (p->p_pid == launchd)
			ppid = 0;
		else if (ppid == launchd)
			ppid = 1;
	}
	td->td_retval[0] = ppid;
	return (0);
}

/*
 * kill(-1, sig) in the Apple root: every process of the Apple root the
 * caller may signal, but for the caller and the launchd (FreeBSD's killpg1
 * likewise leaves out the caller, init and system processes).  Never a
 * process outside it.
 */
static int
darwin_apple_killall(struct thread *td, int sig, pid_t launchd)
{
	struct proc *p;
	bool found = false;

	if (sig < 0 || sig > _SIG_MAXSIG)
		return (EINVAL);
	sx_slock(&allproc_lock);
	FOREACH_PROC_IN_SYSTEM(p) {
		if (p == td->td_proc || p->p_pid == launchd ||
		    p->p_state == PRS_NEW ||
		    p->p_sysent != td->td_proc->p_sysent ||
		    !darwin_proc_apple(p))
			continue;
		PROC_LOCK(p);
		if ((p->p_flag & (P_SYSTEM | P_WEXIT)) == 0 &&
		    p_cansignal(td, p, sig) == 0) {
			found = true;
			if (sig != 0)
				kern_psignal(p, sig);
		}
		PROC_UNLOCK(p);
	}
	sx_sunlock(&allproc_lock);
	return (found ? 0 : ESRCH);
}

/* kill(pid, signum, posix) (37) */
int
darwin_kill(struct thread *td, void *argp)
{
	register_t *a = argp;
	pid_t pid = (pid_t)a[0], launchd;

	if (pid == -1 && darwin_proc_apple(td->td_proc)) {
		launchd = darwin_apple_launchd();
		return (darwin_apple_killall(td, (int)a[1], launchd));
	}
	return (kern_kill(td, darwin_apple_pid_in(td, pid), (int)a[1]));
}
