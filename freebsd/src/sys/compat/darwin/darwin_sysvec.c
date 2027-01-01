/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Darwin (macOS) arm64 ABI: the sysentvec Mach-O processes run under.
 *
 * Darwin enters the kernel with `svc #0x80` and the call number in x16:
 * x16 >= 0 is a BSD syscall, x16 < 0 is Mach trap -x16, x16 == 0 is the
 * indirect syscall(2) with the number in x0. BSD errors come back as they do
 * on FreeBSD (carry set, errno in x0), with Darwin's errno numbers.
 *
 * Mach traps reuse the handlers of options COMPAT_MACH (NextBSD), found
 * through the FreeBSD syscall slots it registered (sysctl mach.syscall.*).
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/exec.h>
#include <sys/fcntl.h>
#include <sys/filedesc.h>
#include <sys/imgact.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/mman.h>
#include <sys/mutex.h>
#include <sys/namei.h>
#include <sys/proc.h>
#include <sys/vnode.h>
#include <sys/signalvar.h>
#include <sys/syscall.h>
#include <sys/syscallsubr.h>
#include <sys/sysctl.h>
#include <sys/sysent.h>

#include <vm/vm.h>
#include <vm/vm_param.h>
#include <vm/pmap.h>
#include <vm/vm_map.h>

#include <machine/armreg.h>
#include <machine/cpu.h>
#include <machine/frame.h>
#include <machine/pcb.h>

#include <sys/mach/mk_timer.h>

#include <compat/darwin/darwin.h>

int darwin_debug = 0;
int darwin_nodyld = 0;

/* not static: darwin_apple.c's sysctls are in it too */
SYSCTL_NODE(_compat, OID_AUTO, darwin, CTLFLAG_RW | CTLFLAG_MPSAFE, 0,
    "Darwin (macOS) binary compatibility");
SYSCTL_INT(_compat_darwin, OID_AUTO, debug, CTLFLAG_RWTUN, &darwin_debug, 0,
    "Log Mach-O execs and unimplemented Darwin calls");
SYSCTL_INT(_compat_darwin, OID_AUTO, nodyld, CTLFLAG_RWTUN, &darwin_nodyld, 0,
    "Testing: ignore LC_LOAD_DYLINKER and enter LC_MAIN directly");

/*
 * The Darling root: absolute paths of Darwin processes are looked up here
 * first and then in /, as /compat/linux is for Linux ones (pwd_altroot).
 * (The Apple root is entered with a chroot instead: docs/darwin.md.)
 */
char darwin_darling_root[MAXPATHLEN] = "/compat/darling";
SYSCTL_STRING(_compat_darwin, OID_AUTO, darling_root, CTLFLAG_RWTUN,
    darwin_darling_root, MAXPATHLEN,
    "The Darling root (dyld, /usr/lib, /System), searched before /");

static struct sysent darwin_sysent[DARWIN_SYS_SIZE];
static const char *darwin_syscallnames[DARWIN_SYS_SIZE];

/*
 * FreeBSD errno -> Darwin errno, where they differ (from both errno.h files).
 * DARWIN_ERRNO(e) carries a Darwin errno FreeBSD has no counterpart for
 * (EBADEXEC) through unchanged.
 */
int
darwin_errno(int error)
{
	if (error >= DARWIN_ERRNO(0))
		return (error - DARWIN_ERRNO(0));
	switch (error) {
	case EIDRM:		return (90);
	case ENOMSG:		return (91);
	case ECANCELED:		return (89);
	case EILSEQ:		return (92);
	case ENOATTR:		return (93);
	case EDOOFUS:		return (EINVAL);
	case EBADMSG:		return (94);
	case EMULTIHOP:		return (95);
	case ENOLINK:		return (97);
	case EPROTO:		return (100);
	case ENOTCAPABLE:	return (107);
	case ECAPMODE:		return (EPERM);
	case ENOTRECOVERABLE:	return (104);
	case EOWNERDEAD:	return (105);
	case EINTEGRITY:	return (EIO);
	/*
	 * FreeBSD's EOPNOTSUPP is 45, Darwin's ENOTSUP; Darwin's EOPNOTSUPP
	 * is 102. 45 is kept until a caller shows which one it expects.
	 */
	default:		return (error);
	}
}

static int
darwin_nosys(struct thread *td, void *args __unused)
{
	u_int code = td->td_sa.code;

	/*
	 * Each call once per process image; with compat.darwin.debug, every
	 * one.  (A rate limit of 20 a second still scrolled the console.)
	 */
	if (darwin_debug || darwin_proc_first_nosys(td->td_proc, code)) {
		if (code >= DARWIN_MACH_BASE && code < DARWIN_SYS_SIZE)
			darwin_log("darwin: pid %d (%s): unimplemented Mach "
			    "trap -%u\n", td->td_proc->p_pid,
			    td->td_proc->p_comm, code - DARWIN_MACH_BASE);
		else
			darwin_log("darwin: pid %d (%s): unimplemented syscall "
			    "%d\n", td->td_proc->p_pid, td->td_proc->p_comm,
			    (int)td->td_sa.original_code);
	}
	/*
	 * A Mach trap returns a kern_return_t. libsyscall falls back from a
	 * _kernelrpc_* trap to its MIG routine (served by mach.ko) when the
	 * trap answers MACH_SEND_INVALID_DEST, as for a kernel without that
	 * trap; so that is the answer here (my choice: xnu's kern_invalid
	 * gives KERN_INVALID_ARGUMENT, but macOS has every trap).
	 */
	if (code >= DARWIN_MACH_BASE && code < DARWIN_SYS_SIZE) {
		td->td_retval[0] = 0x10000003;	/* MACH_SEND_INVALID_DEST */
		return (0);
	}
	return (ENOSYS);
}

/*
 * map_with_linking_np (550): dyld maps a page-in-linked image's data pages
 * with it.  Every process tries it once and, on ENOSYS, binds the pages
 * itself, which works; so this is ENOSYS without the log line darwin_nosys
 * writes (5868 lines an hour with a session up).
 */
static int
darwin_map_with_linking_np(struct thread *td __unused, void *args __unused)
{

	return (ENOSYS);
}

/*
 * kdebug_trace (180): an event for a trace nothing records here, which
 * xnu takes and drops with tracing off: 0, without darwin_nosys's line
 * (about 50 programs a session wrote one).
 */
static int
darwin_kdebug_trace(struct thread *td __unused, void *args __unused)
{

	return (0);
}

static struct sysent darwin_nosys_sysent = {
	.sy_narg = 0,
	.sy_call = darwin_nosys,
	.sy_thrcnt = SY_THR_STATIC,
};

/* A cancellation point reached with a cancel pending (darwin_pthread.c). */
static int
darwin_canceled(struct thread *td __unused, void *args __unused)
{

	return (EINTR);
}

static struct sysent darwin_canceled_sysent = {
	.sy_narg = 0,
	.sy_call = darwin_canceled,
	.sy_thrcnt = SY_THR_STATIC,
};

/*
 * xnu's "/.resolve/N/path" (vfs_lookup.c): path, looked up with the
 * resolve flags N.  Setup Assistant's mbsystemadministration writes the
 * setup user's dictionary and .AppleSetupDone through it.  The rest of
 * the string is an absolute path in the caller's memory already, so a
 * path argument that starts so is moved past the prefix as the call is
 * entered: every call that takes a path sees it, darwin.ko's and
 * FreeBSD's alike.  The flags are not applied (my choice: the path is
 * looked up as any other).
 */
#define	DARWIN_RESOLVE		"/.resolve/"
#define	DARWIN_RESOLVE_LEN	(sizeof(DARWIN_RESOLVE) - 1)
/*
 * And xnu's "/.nofollow/path": path, with no symbolic link followed on the
 * way (O_NOFOLLOW_ANY).  nsurlsessiond makes its download directories
 * through it, and mobileassetd its assets: "/.nofollow/Users/..." was
 * looked up as a directory ".nofollow" on the read-only System volume, and
 * every background download failed ("You don't have permission").  Moved
 * past in the same way, not applied either.
 */
#define	DARWIN_NOFOLLOW		"/.nofollow/"
#define	DARWIN_NOFOLLOW_LEN	(sizeof(DARWIN_NOFOLLOW) - 1)

/* the calls that take paths, and which arguments (a bit for each) */
static const struct {
	const char	*name;
	uint8_t		args;
} darwin_path_calls[] = {
	{ "__pthread_chdir", 0x1 },
	{ "access", 0x1 }, { "chdir", 0x1 }, { "chflags", 0x1 },
	{ "chmod", 0x1 }, { "chmod_extended", 0x1 }, { "chown", 0x1 },
	{ "chroot", 0x1 }, { "execve", 0x1 }, { "faccessat", 0x2 },
	{ "fchmodat", 0x2 }, { "fchownat", 0x2 }, { "fsctl", 0x1 },
	{ "fstatat64", 0x2 }, { "getattrlist", 0x1 }, { "getattrlistat", 0x2 },
	{ "getxattr", 0x1 }, { "guarded_open_dprotected_np", 0x1 },
	{ "guarded_open_np", 0x1 }, { "lchown", 0x1 }, { "link", 0x3 },
	{ "linkat", 0xa }, { "listxattr", 0x1 }, { "lstat64", 0x1 },
	{ "lstat64_extended", 0x1 }, { "mkdir", 0x1 }, { "mkdirat", 0x2 },
	{ "mkfifo", 0x1 }, { "mount", 0x2 }, { "open", 0x1 },
	{ "open_dprotected_np", 0x1 }, { "open_nocancel", 0x1 },
	{ "openat", 0x2 }, { "openat_dprotected_np", 0x2 },
	{ "openat_nocancel", 0x2 }, { "pathconf", 0x1 },
	{ "posix_spawn", 0x2 }, { "readlink", 0x1 }, { "readlinkat", 0x2 },
	{ "removexattr", 0x1 }, { "rename", 0x3 }, { "renameat", 0xa },
	{ "renameatx_np", 0xa }, { "rmdir", 0x1 }, { "setattrlist", 0x1 },
	{ "setattrlistat", 0x2 }, { "setxattr", 0x1 }, { "stat64", 0x1 },
	{ "stat64_extended", 0x1 }, { "statfs64", 0x1 },
	{ "symlink", 0x2 },		/* the link's path; not its contents */
	{ "symlinkat", 0x4 }, { "truncate", 0x1 }, { "unlink", 0x1 },
	{ "unlinkat", 0x2 }, { "unmount", 0x1 }, { "utimes", 0x1 },
};
static uint8_t darwin_path_args[DARWIN_SYS_SIZE];	/* by call number */

/*
 * *argp, a path in user memory: past a "/.resolve/N" or "/.nofollow"
 * prefix, if it has one
 */
static void
darwin_resolve_prefix(register_t *argp)
{
	char buf[DARWIN_RESOLVE_LEN + 12];
	size_t i;
	int error;

	if (*argp == 0)
		return;
	/* a path longer than buf is ENAMETOOLONG here, with buf filled */
	error = copyinstr((const void *)*argp, buf, sizeof(buf), NULL);
	if (error != 0 && error != ENAMETOOLONG)
		return;		/* the call itself reports the fault */
	if (strncmp(buf, DARWIN_NOFOLLOW, DARWIN_NOFOLLOW_LEN) == 0) {
		*argp += DARWIN_NOFOLLOW_LEN - 1;	/* at the path's '/' */
		return;
	}
	if (strncmp(buf, DARWIN_RESOLVE, DARWIN_RESOLVE_LEN) != 0)
		return;
	for (i = DARWIN_RESOLVE_LEN; i < sizeof(buf) && buf[i] >= '0' &&
	    buf[i] <= '9'; i++)
		;
	if (i == DARWIN_RESOLVE_LEN || i >= sizeof(buf) || buf[i] != '/')
		return;
	*argp += i;		/* at the path's own '/' */
}

static int
darwin_fetch_syscall_args(struct thread *td)
{
	struct syscall_args *sa = &td->td_sa;
	register_t *ap = td->td_frame->tf_x;
	/*
	 * The number is w16, as in xnu (an int): libsystem_kernel's
	 * mach_absolute_time takes its trap with "mov w16, #-3", the upper
	 * half of x16 zero.
	 */
	int64_t num = (int32_t)ap[16];
	int first = 0;

	if (num == 0) {			/* syscall(number, ...) */
		num = (int32_t)ap[0];
		first = 1;
	}
	sa->original_code = (u_int)num;
	if ((uint64_t)ap[16] == DARWIN_PLATFORM_TRAP_NO) {
		sa->code = DARWIN_SYS_PLATFORM;
		sa->callp = &darwin_sysent[DARWIN_SYS_PLATFORM];
	} else if (num > 0 && num < DARWIN_SYS_MAXSYSCALL) {
		sa->code = num;
		sa->callp = &darwin_sysent[num];
		if (__predict_false(darwin_syscall_canceled(td, sa->code)))
			sa->callp = &darwin_canceled_sysent;
	} else if (num < 0 && -num < DARWIN_MACH_MAXTRAP && first == 0) {
		sa->code = DARWIN_MACH_BASE - num;
		sa->callp = &darwin_sysent[sa->code];
	} else {
		sa->code = (u_int)num;
		sa->callp = &darwin_nosys_sysent;
	}
	memcpy(sa->args, &ap[first], nitems(sa->args) * sizeof(register_t));
	if (sa->code < DARWIN_SYS_SIZE && darwin_path_args[sa->code] != 0) {
		int i;

		for (i = 0; i < 8; i++)
			if ((darwin_path_args[sa->code] & (1 << i)) != 0)
				darwin_resolve_prefix(&sa->args[i]);
	}
	td->td_retval[0] = 0;
	td->td_retval[1] = 0;
	darwin_settid_enter(td);
	return (0);
}

/* arm64 svc_handler(): Darwin's system calls are `svc #0x80`. */
static int
darwin_trap(struct thread *td)
{

	return ((td->td_frame->tf_esr & ESR_ELx_ISS_MASK) == 0x80 ? 0 : 1);
}

static void
darwin_set_syscall_retval(struct thread *td, int error)
{

	darwin_settid_leave(td);
	cpu_set_syscall_retval(td, error);
	/* Mach traps return kern_return_t values; leave those alone. */
	if (__predict_false(error > 0) && td->td_sa.code < DARWIN_MACH_BASE)
		td->td_frame->tf_x[0] = darwin_errno(error);
}

/*
 * The initial stack, as xnu builds it (top down): the argument, environment
 * and "apple" strings, then 16-byte aligned at sp:
 *
 *	[mach_header *]	only when dyld is entered (imgp->reloc_base != 0)
 *	argc
 *	argv[0..argc-1], NULL
 *	envp[0..envc-1], NULL
 *	apple[0..], NULL	"executable_path=...", "stack_guard=...", ...
 *
 * Signed images also get "executable_cdhash=" and "executable_boothash="
 * (darwin_cs_apple_strings()).
 */
#define	DARWIN_NAPPLE	6	/* at most */
/* "executable_path=" and a whole path (xnu passes it up to MAXPATHLEN) */
#define	DARWIN_EXECPATH_SIZE	(sizeof("executable_path=") + MAXPATHLEN)

static int
darwin_copyout_strings(struct image_params *imgp, uintptr_t *stack_base)
{
	char small[DARWIN_NAPPLE - 1][96], *apple[DARWIN_NAPPLE];
	uintptr_t applep[DARWIN_NAPPLE];
	struct darwin_csblob *cs;
	uint64_t rnd[4], textoff;
	uintptr_t destp, ustringp, *vectp;
	char *stringp;
	size_t len;
	int argc, envc, i, napple, nvec, error = 0;

	CTASSERT(sizeof(small[0]) >= D_CS_APPLE_STRLEN);
	destp = PROC_PS_STRINGS(imgp->proc);
	imgp->ps_strings = (void *)destp;

	arc4rand(rnd, sizeof(rnd), 0);
	apple[0] = malloc(DARWIN_EXECPATH_SIZE, M_TEMP, M_WAITOK);
	for (i = 1; i < DARWIN_NAPPLE; i++)
		apple[i] = small[i - 1];
	snprintf(apple[0], DARWIN_EXECPATH_SIZE, "executable_path=%s",
	    imgp->execpath != NULL ? imgp->execpath : imgp->args->fname);
	snprintf(apple[1], sizeof(small[0]), "stack_guard=0x%jx",
	    (uintmax_t)(rnd[0] & ~0xffUL));
	snprintf(apple[2], sizeof(small[0]), "malloc_entropy=0x%jx,0x%jx",
	    (uintmax_t)rnd[1], (uintmax_t)rnd[2]);
	snprintf(apple[3], sizeof(small[0]), "ptr_munge=0x%jx",
	    (uintmax_t)rnd[3]);
	napple = 4;
	(void)darwin_pdata_cs(imgp->proc, &cs, &textoff);
	if (darwin_cs_apple_strings(cs, apple[4], apple[5]))
		napple = 6;
	darwin_cs_rele(cs);
	for (i = 0; i < napple; i++) {
		len = strlen(apple[i]) + 1;
		destp -= len;
		if (copyout(apple[i], (void *)destp, len) != 0) {
			error = EFAULT;
			break;
		}
		applep[i] = destp;
	}
	free(apple[0], M_TEMP);
	if (error != 0)
		return (error);

	/* Argument and environment strings, as one block. */
	destp -= ARG_MAX - imgp->args->stringspace;
	destp = rounddown2(destp, sizeof(void *));
	ustringp = destp;
	if (copyout(imgp->args->begin_argv, (void *)ustringp,
	    ARG_MAX - imgp->args->stringspace) != 0)
		return (EFAULT);
	/* for sysctl KERN_PROCARGS/KERN_PROCARGS2 (darwin_sysctl.c) */
	darwin_pdata_set_strings(imgp->proc, ustringp,
	    ARG_MAX - imgp->args->stringspace, imgp->args->argc);

	argc = imgp->args->argc;
	envc = imgp->args->envc;
	nvec = (imgp->reloc_base != 0) + 1 + argc + 1 + envc + 1 +
	    napple + 1;
	vectp = (uintptr_t *)rounddown2(destp - nvec * sizeof(uintptr_t), 16);
	*stack_base = (uintptr_t)vectp;

	if (imgp->reloc_base != 0 && suword(vectp++, imgp->reloc_base) != 0)
		return (EFAULT);
	if (suword(vectp++, argc) != 0)
		return (EFAULT);

	stringp = imgp->args->begin_argv;
	imgp->argv = vectp;
	for (i = 0; i < argc; i++) {
		if (suword(vectp++, ustringp) != 0)
			return (EFAULT);
		len = strlen(stringp) + 1;
		stringp += len;
		ustringp += len;
	}
	if (suword(vectp++, 0) != 0)
		return (EFAULT);

	imgp->envv = vectp;
	for (i = 0; i < envc; i++) {
		if (suword(vectp++, ustringp) != 0)
			return (EFAULT);
		len = strlen(stringp) + 1;
		stringp += len;
		ustringp += len;
	}
	if (suword(vectp++, 0) != 0)
		return (EFAULT);

	for (i = 0; i < napple; i++)
		if (suword(vectp++, applep[i]) != 0)
			return (EFAULT);
	if (suword(vectp, 0) != 0)
		return (EFAULT);
	return (0);
}

/* Everything is laid out by darwin_copyout_strings(). */
static int
darwin_fixup(uintptr_t *stack_base __unused, struct image_params *imgp __unused)
{

	return (0);
}

/*
 * Top Byte Ignore for user data addresses, as xnu sets it for every process
 * (TCR_EL1_BASE in osfmk/arm64/proc_reg.h: TCR_TBI0_TOPBYTE_IGNORED, with
 * TCR_TBID0_TBI_DATA_ONLY on PAC hardware). exec_setregs() turns it on only
 * for FreeBSD binaries new enough by p_osrel, which a Mach-O image doesn't
 * have. arm64e code needs it: with TBI the data keys' PAC leaves the top
 * byte alone, and libobjc keeps a flag there in signed pointers
 * (class_data_bits_t's FAST_IS_RW_POINTER, bit 63).
 *
 * TBID0 (TBI for data only) is not set: FreeBSD switches only the fields in
 * MD_TCR_FIELDS (TBI0) per process. Without it, code pointers' PAC also
 * leaves the top byte alone; signing and authenticating agree within the
 * process, so only the PAC's width differs from macOS.
 */
static void
darwin_exec_tbi(struct thread *td)
{
	uint64_t tcr, asid;

	td->td_proc->p_md.md_tcr = TCR_TBI0;
	tcr = READ_SPECIALREG(tcr_el1);
	if ((tcr & MD_TCR_FIELDS) == TCR_TBI0)
		return;
	tcr = (tcr & ~MD_TCR_FIELDS) | TCR_TBI0;
	WRITE_SPECIALREG(tcr_el1, tcr);
	isb();
	/* TCR_EL1.TBI0 may be cached in the TLB (as exec_setregs()) */
	asid = READ_SPECIALREG(ttbr0_el1) & TTBR_ASID_MASK;
	__asm __volatile(
	    "tlbi aside1is, %0		\n"
	    "dsb ish			\n"
	    "isb			\n"
	    : : "r" (asid));
}

static void
darwin_exec_setregs(struct thread *td, struct image_params *imgp,
    uintptr_t stack)
{
	struct trapframe *tf = td->td_frame;

	exec_setregs(td, imgp, stack);
	darwin_sr_setregs(td);		/* the shared region's A keys */
	darwin_exec_tbi(td);
	/*
	 * xnu runs a process whose code isn't arm64e with user JOP disabled:
	 * pointer authentication off in userspace, where it uses the same
	 * arm64e system libraries (the Apple root's shared cache), whose
	 * checks of its unsigned pointers then pass. Without it a plain
	 * arm64 program died there with SIGILL (FEAT_FPAC) in the first
	 * library authenticating one, e.g. _Block_copy.
	 */
	ptrauth_user_disable(td->td_proc, !darwin_pdata_arm64e(td->td_proc));
	tf->tf_x[0] = 0;
	tf->tf_lr = 0;
	if (imgp->reloc_base == 0) {
		/* Entering the program itself: main(argc, argv, envp, apple). */
		tf->tf_x[0] = imgp->args->argc;
		tf->tf_x[1] = (uintptr_t)imgp->argv;
		tf->tf_x[2] = (uintptr_t)imgp->envv;
		tf->tf_x[3] = (uintptr_t)((uintptr_t *)imgp->envv +
		    imgp->args->envc + 1);
	}
	/*
	 * Still in the default audit session (started from FreeBSD): join
	 * the uid's login session (mach_audit.c). Here, not in sv_onexec,
	 * because exec is done with the old credential by now.
	 */
	(void)mach_audit_session_join_login(td->td_proc);
}

/*
 * Entering a Darwin image: absolute paths look in the Darling root first.
 * (A process chrooted to the Apple root finds no Darling root there.)
 */
static int
darwin_onexec(struct proc *p __unused, struct image_params *imgp __unused)
{
	struct nameidata nd;
	struct thread *td = curthread;

	NDINIT(&nd, LOOKUP, FOLLOW, UIO_SYSSPACE, darwin_darling_root);
	if (namei(&nd) != 0) {
		/* No Darling root: everything resolves in / */
		pwd_altroot(td, NULL);
		return (0);
	}
	NDFREE_PNBUF(&nd);
	pwd_altroot(td, nd.ni_vp);
	vrele(nd.ni_vp);
	return (0);
}

/* Leaving a Darwin image (for any image, Darwin's included, which sets it again). */
static void
darwin_onexec_old(struct thread *td)
{

	pwd_altroot(td, NULL);
	/* the new image's ABI may not be ours, to do it at the call's end */
	darwin_settid_leave(td);
	darwin_pdata_exec(td->td_proc);
}

/*
 * Platform calls: svc #0x80 with x16 = 0x80000000 and the operation in x3
 * (xnu's platform_syscall). x0 and x1 are left as they were unless the
 * operation returns something.
 */
static int
darwin_platform_syscall(struct thread *td, void *argp)
{
	register_t *args = argp;

	td->td_retval[0] = args[0];
	td->td_retval[1] = args[1];
	switch (args[3]) {
	case 0:		/* sys_icache_invalidate(addr, len) */
		/* No range operation needed: CTR_EL0.IDC=1; DIC=0 needs this. */
		__asm __volatile("dsb ish; ic ialluis; dsb ish; isb" ::: "memory");
		return (0);
	case 1:		/* sys_dcache_flush(addr, len) */
		__asm __volatile("dsb ish" ::: "memory");
		return (0);
	case 2:		/* thread_set_tsd_base / set cthread self */
		td->td_pcb->pcb_tpidrro_el0 = args[0];
		WRITE_SPECIALREG(tpidrro_el0, args[0]);
		return (0);
	case 3:		/* get cthread self */
		td->td_retval[0] = td->td_pcb->pcb_tpidrro_el0;
		return (0);
	default:
		return (darwin_nosys(td, argp));
	}
}

/* thread_selfid(): a system-wide unique thread ID. */
static int
darwin_thread_selfid(struct thread *td, void *args __unused)
{

	td->td_retval[0] = td->td_tid;
	return (0);
}

/*
 * mach_msg2_trap (-47): the mach_msg of current libsyscall (macOS 13 on),
 * served by mach.ko's mach_msg_overwrite_trap. xnu's osfmk/ipc/mach_msg.c
 * mach_msg2_trap takes eight registers:
 *	data, options64, bits|send_size<<32, remote|local<<32,
 *	voucher|id<<32, desc_count|rcv_name<<32, rcv_size|priority<<32, timeout
 * Without MACH64_MSG_VECTOR, data is the message buffer for both the send
 * and the receive. With it, data is an array of mach_msg_vector_t: [0] the
 * message (msgv_data, msgv_rcv_addr, msgv_send_size, msgv_rcv_size), [1]
 * optional auxiliary data; the send count is in send_size's place, the
 * receive count in rcv_size's.
 *
 * xnu builds the sent header from the registers and never reads the
 * buffer's header slot (ipc_kmsg_get_and_inflate_from_user), nor, for a
 * complex message, its descriptor count. mach.ko's trap reads both from the
 * buffer, so they are written there first when they differ (my choice: the
 * user's header slot changes, which xnu leaves alone; libsyscall's
 * mach_msg() passes the header it read from that buffer, so they agree).
 *
 * Auxiliary data is not carried (mach.ko's messages have none): sent aux
 * data is dropped (logged with compat.darwin.debug); a receiver that gives
 * an aux buffer gets xnu's empty aux header, msgdh_size 0, as its EOF
 * (ipc_kmsg_put_to_user). MACH64_RCV_LINEAR_VECTOR (kevent) is not handled.
 * The 64-bit options' high bits (call-type hints, IPC policy) are dropped;
 * the low 32 are the classic mach_msg options.
 */
#define	D_MACH64_MSG_VECTOR		0x0000000100000000ULL
#define	D_MACH64_RCV_LINEAR_VECTOR	0x1000000000000000ULL
#define	D_MACH_SEND_MSG			0x00000001
#define	D_MACH_RCV_MSG			0x00000002
#define	D_MACH_MSGH_BITS_COMPLEX	0x80000000U
#define	D_MACH_SEND_INVALID_DATA	0x10000002
#define	D_MACH_SEND_MSG_TOO_SMALL	0x10000008
#define	D_MACH_SEND_INVALID_OPTIONS	0x10000013
#define	D_MACH_RCV_INVALID_DATA		0x10004008

struct darwin_msg_vector {
	uint64_t	msgv_data;
	uint64_t	msgv_rcv_addr;
	uint32_t	msgv_send_size;
	uint32_t	msgv_rcv_size;
};

struct darwin_msg_header {
	uint32_t	msgh_bits;
	uint32_t	msgh_size;
	uint32_t	msgh_remote_port;
	uint32_t	msgh_local_port;
	uint32_t	msgh_voucher_port;
	int32_t		msgh_id;
	uint32_t	msgh_descriptor_count;	/* complex messages only */
};

static int
darwin_mach_msg2(struct thread *td, void *argp)
{
	register_t *a = argp, ow[8];
	uint64_t opt = a[1], mb_ss = a[2], mr_lp = a[3], mv_id = a[4];
	uint64_t dc_rn = a[5], rs_pr = a[6];
	struct darwin_msg_vector vec[2];
	struct darwin_msg_header want, have;
	uint64_t msg, rcv_msg, aux_rcv = 0;
	uint32_t send_size, rcv_size, nvec = 0, aux_rcv_size = 0;
	size_t hsize;
	int error;

	if (opt & D_MACH64_RCV_LINEAR_VECTOR) {
		DARWIN_DPRINTF("pid %d: mach_msg2 linear vector receive not "
		    "supported\n", td->td_proc->p_pid);
		td->td_retval[0] = D_MACH_SEND_INVALID_OPTIONS;
		return (0);
	}
	if (opt & D_MACH64_MSG_VECTOR) {
		nvec = MAX((uint32_t)(mb_ss >> 32), (uint32_t)rs_pr);
		if (nvec == 0 || nvec > 2) {
			td->td_retval[0] = D_MACH_SEND_INVALID_OPTIONS;
			return (0);
		}
		memset(vec, 0, sizeof(vec));
		if (copyin((void *)a[0], vec, nvec * sizeof(vec[0])) != 0) {
			td->td_retval[0] = D_MACH_RCV_INVALID_DATA;
			return (0);
		}
		msg = vec[0].msgv_data;
		rcv_msg = vec[0].msgv_rcv_addr != 0 ? vec[0].msgv_rcv_addr : msg;
		send_size = vec[0].msgv_send_size;
		rcv_size = vec[0].msgv_rcv_size;
		if (nvec == 2) {
			if (vec[1].msgv_send_size != 0 && (opt & D_MACH_SEND_MSG))
				DARWIN_DPRINTF("pid %d: mach_msg2 aux data "
				    "(%u bytes) dropped\n", td->td_proc->p_pid,
				    vec[1].msgv_send_size);
			aux_rcv = vec[1].msgv_rcv_addr != 0 ?
			    vec[1].msgv_rcv_addr : vec[1].msgv_data;
			aux_rcv_size = vec[1].msgv_rcv_size;
		}
	} else {
		msg = rcv_msg = a[0];
		send_size = (uint32_t)(mb_ss >> 32);
		rcv_size = (uint32_t)rs_pr;
	}

	if (opt & D_MACH_SEND_MSG) {
		want.msgh_bits = (uint32_t)mb_ss;
		want.msgh_size = send_size;
		want.msgh_remote_port = (uint32_t)mr_lp;
		want.msgh_local_port = (uint32_t)(mr_lp >> 32);
		want.msgh_voucher_port = (uint32_t)mv_id;
		want.msgh_id = (int32_t)(mv_id >> 32);
		want.msgh_descriptor_count = (uint32_t)dc_rn;
		hsize = (want.msgh_bits & D_MACH_MSGH_BITS_COMPLEX) ?
		    sizeof(want) : offsetof(struct darwin_msg_header,
		    msgh_descriptor_count);
		if (send_size < hsize) {
			td->td_retval[0] = D_MACH_SEND_MSG_TOO_SMALL;
			return (0);
		}
		error = copyin((void *)msg, &have, hsize);
		if (error == 0 && memcmp(&have, &want, hsize) != 0)
			error = copyout(&want, (void *)msg, hsize);
		if (error != 0) {
			td->td_retval[0] = D_MACH_SEND_INVALID_DATA;
			return (0);
		}
	}

	ow[0] = msg;
	ow[1] = (uint32_t)opt;
	ow[2] = send_size;
	ow[3] = rcv_size;
	ow[4] = (uint32_t)(dc_rn >> 32);	/* rcv_name */
	ow[5] = (uint32_t)a[7];			/* timeout */
	ow[6] = (uint32_t)(rs_pr >> 32);	/* priority */
	ow[7] = rcv_msg == msg ? 0 : rcv_msg;
	error = mach_darwin_msg_overwrite(td, ow);
	if (error == 0 && td->td_retval[0] == 0 && (opt & D_MACH_RCV_MSG) &&
	    aux_rcv != 0 && aux_rcv_size >= 8) {
		static const uint64_t eof_aux = 0;	/* msgdh_size 0 */

		(void)copyout(&eof_aux, (void *)aux_rcv, sizeof(eof_aux));
	}
	return (error);
}

/*
 * crossarch_trap(name): Rosetta's namespace call. A native process gets
 * xnu's answer (kern_crossarch.c): EINVAL for an unknown namespace, else
 * ENOTSUP (Darwin's 45, FreeBSD's EOPNOTSUPP).
 */
#define	D_CROSSARCH_MAX_VALID_NAMESPACE	1	/* CROSSARCH_ROSETTA */

static int
darwin_crossarch_trap(struct thread *td __unused, void *argp)
{
	register_t *args = argp;

	if ((uint32_t)args[0] > D_CROSSARCH_MAX_VALID_NAMESPACE)
		return (EINVAL);
	return (EOPNOTSUPP);
}

/*
 * Mach fast traps -3 and -4: the counter at 24 MHz (mach_abstime.h).  User
 * space reads the counter itself where the commpage says it may.
 */
static int
darwin_mach_absolute_time(struct thread *td, void *args __unused)
{

	td->td_retval[0] = mach_abstime_now();
	return (0);
}

/*
 * mach_generate_activity_id(target, count, activity_id) (-43): count (1 to
 * 16) ids from one machine-wide counter, the first stored, as xnu's
 * ipc_voucher.c (target isn't looked at there either).  libdispatch makes
 * os_activity ids with it and aborts without ("Could not generate an
 * activity ID").
 */
static uint64_t darwin_activity_id = 1;

static int
darwin_generate_activity_id(struct thread *td, void *argp)
{
	register_t *a = argp;
	int count = (int)a[1];
	uint64_t id;

	if (count <= 0 || count > 16) {
		td->td_retval[0] = 4;		/* KERN_INVALID_ARGUMENT */
		return (0);
	}
	id = atomic_fetchadd_64(&darwin_activity_id, count);
	/* xnu returns copyout's error as the kern_return_t */
	td->td_retval[0] = copyout(&id, (void *)a[2], sizeof(id));
	return (0);
}

/*
 * msync(addr, len, flags) (65, and msync_nocancel 405): xnu's flags are
 * MS_ASYNC 1, MS_INVALIDATE 2, MS_KILLPAGES 4, MS_DEACTIVATE 8 and MS_SYNC
 * 0x10; FreeBSD's MS_SYNC is 0.  Both MS_ASYNC and MS_SYNC is EINVAL, as in
 * xnu; MS_KILLPAGES and MS_DEACTIVATE (page hints) are taken and dropped.
 * IconServices' cache (CoreFSCache) msyncs what it writes and logged
 * "msync() failed with errno = 78" for each element without it.
 */
#define	DARWIN_MS_ASYNC		0x01
#define	DARWIN_MS_INVALIDATE	0x02
#define	DARWIN_MS_KILLPAGES	0x04
#define	DARWIN_MS_DEACTIVATE	0x08
#define	DARWIN_MS_SYNC		0x10

static int
darwin_msync(struct thread *td, void *argp)
{
	register_t *a = argp;
	int dflags = (int)a[2], flags = 0;

	if ((dflags & ~(DARWIN_MS_ASYNC | DARWIN_MS_INVALIDATE |
	    DARWIN_MS_KILLPAGES | DARWIN_MS_DEACTIVATE | DARWIN_MS_SYNC)) != 0 ||
	    ((dflags & DARWIN_MS_ASYNC) && (dflags & DARWIN_MS_SYNC)))
		return (EINVAL);
	if (dflags & DARWIN_MS_ASYNC)
		flags |= MS_ASYNC;
	if (dflags & DARWIN_MS_INVALIDATE)
		flags |= MS_INVALIDATE;
	return (kern_msync(td, (uintptr_t)a[0], (size_t)a[1], flags));
}

/*
 * mincore(addr, len, vec) (78): a byte a page, Darwin's pages being the
 * host's (the commpage's page shift).  Bits 0x1-0x10 mean the same in
 * both; FreeBSD's superpage index (0x60) would read as xnu's
 * MINCORE_PAGED_OUT and MINCORE_COPIED, so it is cleared afterwards.
 * The address may carry a pointer-authentication signature above the
 * 48-bit user address (SQLite checks each of a table of pointers, signed
 * ones too, and traps on ENOMEM); xnu strips it, so it is dropped here.
 * Without it, the system triald (in libsqlite3) trapped at every start;
 * analyticsd, waiting on triald while holding a lock, then hung the ASL
 * messages loginwindow logs at login (the boot screen never went away).
 */
#define	DARWIN_MINCORE_BITS	0x1f
#define	DARWIN_USER_VA_MASK	((1UL << 48) - 1)

static int
darwin_mincore(struct thread *td, void *argp)
{
	register_t *a = argp;
	uintptr_t addr = (uintptr_t)a[0] & DARWIN_USER_VA_MASK;
	size_t len = (size_t)a[1], n, off, i, chunk;
	char *vec = (char *)a[2];
	char buf[256];
	int error;

	error = kern_mincore(td, addr, len, vec);
	if (error != 0)
		return (error);
	n = atop(round_page((addr & PAGE_MASK) + len));
	for (off = 0; off < n; off += chunk) {
		chunk = MIN(n - off, sizeof(buf));
		if ((error = copyin(vec + off, buf, chunk)) != 0)
			return (error);
		for (i = 0; i < chunk; i++)
			buf[i] &= DARWIN_MINCORE_BITS;
		if ((error = copyout(buf, vec + off, chunk)) != 0)
			return (error);
	}
	return (0);
}

/* mach_timebase_info_trap(info): nanoseconds per tick as numer/denom. */
static int
darwin_mach_timebase_info(struct thread *td, void *argp)
{
	register_t *args = argp;
	uint32_t tb[2] = { MACH_TIMEBASE_NUMER, MACH_TIMEBASE_DENOM };

	/* KERN_SUCCESS, or KERN_INVALID_ADDRESS (1) */
	td->td_retval[0] = copyout(tb, (void *)args[0], sizeof(tb)) == 0 ? 0 : 1;
	return (0);
}

/*
 * _exclaves_ctl_trap (-88): xnu built without CONFIG_EXCLAVES answers
 * KERN_NOT_SUPPORTED, and so does a Mac without exclaves.  Here there
 * are none either.  The generic answer for an unknown trap
 * (MACH_SEND_INVALID_DEST) made diagnosticd trap at start, so log stream
 * never got anything.
 */
static int
darwin_exclaves_ctl(struct thread *td, void *argp __unused)
{

	td->td_retval[0] = 46;		/* KERN_NOT_SUPPORTED */
	return (0);
}

struct sysentvec darwin_sysvec = {
	.sv_size	= DARWIN_SYS_SIZE,
	.sv_table	= darwin_sysent,
	.sv_fixup	= darwin_fixup,
	.sv_sendsig	= darwin_sendsig,
	.sv_name	= "Darwin Mach-O64",
	.sv_minsigstksz	= MINSIGSTKSZ,
	.sv_minuser	= DARWIN_MINUSER,
	.sv_maxuser	= VM_MAXUSER_ADDRESS,
	.sv_usrstack	= USRSTACK,
	.sv_psstrings	= PS_STRINGS,
	.sv_psstringssz	= sizeof(struct ps_strings),
	.sv_stackprot	= VM_PROT_READ | VM_PROT_WRITE,
	.sv_copyout_strings = darwin_copyout_strings,
	.sv_setregs	= darwin_exec_setregs,
	.sv_trapsignal	= darwin_trapsignal,	/* faults as Mach exceptions */
	.sv_flags	= SV_ABI_DARWIN | SV_LP64,
	.sv_set_syscall_retval = darwin_set_syscall_retval,
	.sv_fetch_syscall_args = darwin_fetch_syscall_args,
	.sv_syscallnames = darwin_syscallnames,
	.sv_trap	= darwin_trap,
	.sv_onexec	= darwin_onexec,
	.sv_onexec_old	= darwin_onexec_old,
};

/* BSD calls whose FreeBSD implementation already has Darwin's ABI. */
static const struct {
	int		darwin;
	int		freebsd;
	const char	*name;
} darwin_same_abi[] = {
	{ 1,	SYS_exit,	"exit" },
	{ 3,	SYS_read,	"read" },
	{ 4,	SYS_write,	"write" },
	{ 6,	SYS_close,	"close" },
	{ 9,	SYS_link,	"link" },
	{ 10,	SYS_unlink,	"unlink" },
	{ 12,	SYS_chdir,	"chdir" },
	{ 13,	SYS_fchdir,	"fchdir" },
	{ 15,	SYS_chmod,	"chmod" },
	{ 16,	SYS_chown,	"chown" },
	{ 23,	SYS_setuid,	"setuid" },
	{ 36,	SYS_sync,	"sync" },
	{ 49,	SYS_getlogin,	"getlogin" },
	{ 50,	SYS_setlogin,	"setlogin" },
	{ 57,	SYS_symlink,	"symlink" },
	{ 59,	SYS_execve,	"execve" },
	{ 60,	SYS_umask,	"umask" },
	{ 61,	SYS_chroot,	"chroot" },
	{ 79,	SYS_getgroups,	"getgroups" },
	{ 80,	SYS_setgroups,	"setgroups" },
	{ 81,	SYS_getpgrp,	"getpgrp" },
	{ 82,	SYS_setpgid,	"setpgid" },
	{ 89,	SYS_getdtablesize, "getdtablesize" },
	{ 95,	SYS_fsync,	"fsync" },
	{ 96,	SYS_setpriority, "setpriority" },
	{ 100,	SYS_getpriority, "getpriority" },
	{ 120,	SYS_readv,	"readv" },
	{ 121,	SYS_writev,	"writev" },
	{ 123,	SYS_fchown,	"fchown" },
	{ 364,	SYS_lchown,	"lchown" },
	{ 124,	SYS_fchmod,	"fchmod" },
	{ 131,	SYS_flock,	"flock" },
	{ 132,	SYS_mkfifo,	"mkfifo" },
	{ 126,	SYS_setreuid,	"setreuid" },	/* sudo */
	{ 127,	SYS_setregid,	"setregid" },
	{ 137,	SYS_rmdir,	"rmdir" },
	{ 147,	SYS_setsid,	"setsid" },
	{ 151,	SYS_getpgid,	"getpgid" },
	{ 154,	SYS_pwrite,	"pwrite" },
	{ 181,	SYS_setgid,	"setgid" },
	{ 182,	SYS_setegid,	"setegid" },
	{ 183,	SYS_seteuid,	"seteuid" },
	{ 200,	SYS_truncate,	"truncate" },
	{ 201,	SYS_ftruncate,	"ftruncate" },
	/* struct pollfd and the POLL* bits Darwin shares are FreeBSD's */
	{ 230,	SYS_poll,	"poll" },
	/*
	 * initgroups(gidsetsize, gidset, gmuid) is xnu's setgroups with the
	 * uid for memberd's dynamic groups; there is no memberd, so gmuid is
	 * dropped (my choice) and the list is set as setgroups (80) sets it.
	 */
	{ 243,	SYS_setgroups,	"initgroups" },
	{ 310,	SYS_getsid,	"getsid" },
	{ 106,	SYS_listen,	"listen" },
	{ 134,	SYS_shutdown,	"shutdown" },	/* SHUT_* are the same */
	{ 408,	SYS_fsync,	"fsync_nocancel" },
	{ 411,	SYS_readv,	"readv_nocancel" },
	{ 412,	SYS_writev,	"writev_nocancel" },
	{ 415,	SYS_pwrite,	"pwrite_nocancel" },
	{ 417,	SYS_poll,	"poll_nocancel" },
	/* getpid (20), getppid (39), kill (37): darwin_apple.c */
	{ 24,	SYS_getuid,	"getuid" },
	{ 25,	SYS_geteuid,	"geteuid" },
	{ 43,	SYS_getegid,	"getegid" },
	{ 47,	SYS_getgid,	"getgid" },
	{ 33,	SYS_access,	"access" },
	{ 41,	SYS_dup,	"dup" },
	{ 53,	SYS_sigaltstack, "sigaltstack" },
	{ 58,	SYS_readlink,	"readlink" },
	{ 73,	SYS_munmap,	"munmap" },
	{ 90,	SYS_dup2,	"dup2" },
	{ 153,	SYS_pread,	"pread" },
	{ 199,	SYS_lseek,	"lseek" },
	{ 327,	SYS_issetugid,	"issetugid" },
	{ 396,	SYS_read,	"read_nocancel" },
	{ 397,	SYS_write,	"write_nocancel" },
	{ 399,	SYS_close,	"close_nocancel" },
	{ 414,	SYS_pread,	"pread_nocancel" },
};

/* Mach traps: xnu's number, and the name COMPAT_MACH registers it under. */
static const struct {
	int		trap;
	const char	*mach;		/* mach.syscall.<mach> */
	const char	*name;		/* xnu's name */
} darwin_mach_traps[] = {
	{ 16,	"mach_port_allocate",	"_kernelrpc_mach_port_allocate_trap" },
	{ 18,	"mach_port_deallocate",	"_kernelrpc_mach_port_deallocate_trap" },
	{ 19,	"mach_port_mod_refs",	"_kernelrpc_mach_port_mod_refs_trap" },
	{ 20,	"mach_port_move_member", "_kernelrpc_mach_port_move_member_trap" },
	{ 21,	"mach_port_insert_right", "_kernelrpc_mach_port_insert_right_trap" },
	{ 22,	"mach_port_insert_member",
	    "_kernelrpc_mach_port_insert_member_trap" },
	{ 23,	"mach_port_extract_member",
	    "_kernelrpc_mach_port_extract_member_trap" },
	{ 24,	"mach_port_construct",	"_kernelrpc_mach_port_construct_trap" },
	{ 25,	"mach_port_destruct",	"_kernelrpc_mach_port_destruct_trap" },
	{ 26,	"mach_reply_port",	"mach_reply_port" },
	{ 27,	"thread_self_trap",	"thread_self_trap" },
	{ 28,	"task_self_trap",	"task_self_trap" },
	{ 29,	"host_self_trap",	"host_self_trap" },
	{ 31,	"mach_msg_trap",	"mach_msg_trap" },
	{ 40,	"mach_port_get_attributes",
	    "_kernelrpc_mach_port_get_attributes_trap" },
	{ 41,	"mach_port_guard",	"_kernelrpc_mach_port_guard_trap" },
	{ 42,	"mach_port_unguard",	"_kernelrpc_mach_port_unguard_trap" },
	{ 44,	"task_name_for_pid",	"task_name_for_pid" },
	{ 45,	"task_for_pid",		"task_for_pid" },
	{ 51,	"macx_triggers",	"macx_triggers" },
	{ 76,	"mach_port_type",	"_kernelrpc_mach_port_type_trap" },
	{ 77,	"mach_port_request_notification",
	    "_kernelrpc_mach_port_request_notification_trap" },
};

static void
darwin_sysent_set(int idx, sy_call_t *fn, int narg, const char *name)
{

	darwin_sysent[idx].sy_call = fn;
	darwin_sysent[idx].sy_narg = narg;
	darwin_sysent[idx].sy_thrcnt = SY_THR_STATIC;
	darwin_syscallnames[idx] = name;
}

/*
 * _kernelrpc_mach_port_request_notification_trap (-77): xnu's takes
 * (target, name, msgid, sync, notify, notifyPoly, previous); mach.ko's is
 * NextBSD's, without target, acting on the caller's own space. Passed
 * straight through, every argument was one off and the call failed
 * (KERN_INVALID_VALUE, which libsyscall does not retry over MIG). So check
 * target as xnu does, the caller's own task or MACH_SEND_INVALID_DEST, and
 * hand mach.ko the rest.
 */
static sy_call_t *darwin_mach_request_notification;

static int
darwin_request_notification_trap(struct thread *td, void *argp)
{
	register_t *a = argp;

	if (!mach_darwin_task_is_self((mach_port_name_t)a[0])) {
		td->td_retval[0] = 0x10000003;	/* MACH_SEND_INVALID_DEST */
		return (0);
	}
	return (darwin_mach_request_notification(td, &a[1]));
}

/* thread_get_special_reply_port (-50): a port name, or MACH_PORT_NULL. */
static int
darwin_special_reply_port_trap(struct thread *td, void *argp __unused)
{

	td->td_retval[0] = mach_darwin_special_reply_port();
	return (0);
}

static int
darwin_mach_slot(const char *mach)
{
	char oid[64];
	size_t len = sizeof(int);
	int slot, error;

	snprintf(oid, sizeof(oid), "mach.syscall.%s", mach);
	error = kernel_sysctlbyname(curthread, oid, &slot, &len, NULL, 0,
	    NULL, 0);
	return (error == 0 ? slot : -1);
}

int
darwin_sysvec_init(void)
{
	int i, slot, nmach;

	for (i = 0; i < DARWIN_SYS_SIZE; i++) {
		darwin_sysent[i] = darwin_nosys_sysent;
		darwin_syscallnames[i] = "#unimplemented";
	}
	darwin_syscallnames[0] = "syscall";

	/* Implemented here: platform calls, the fast time traps, the timebase. */
	darwin_sysent_set(DARWIN_SYS_PLATFORM, darwin_platform_syscall, 4,
	    "platform_syscall");
	darwin_sysent_set(DARWIN_MACH_BASE + 3, darwin_mach_absolute_time, 0,
	    "mach_absolute_time");
	darwin_sysent_set(DARWIN_MACH_BASE + 4, darwin_mach_absolute_time, 0,
	    "mach_continuous_time");
	darwin_sysent_set(DARWIN_MACH_BASE + 89, darwin_mach_timebase_info, 1,
	    "mach_timebase_info_trap");
	darwin_sysent_set(DARWIN_MACH_BASE + 43, darwin_generate_activity_id, 3,
	    "mach_generate_activity_id");
	darwin_sysent_set(DARWIN_MACH_BASE + 88, darwin_exclaves_ctl, 8,
	    "_exclaves_ctl_trap");
	darwin_sysent_set(DARWIN_MACH_BASE + 50, darwin_special_reply_port_trap,
	    0, "thread_get_special_reply_port");
	darwin_sysent_set(DARWIN_MACH_BASE + 32, mach_darwin_msg_overwrite, 8,
	    "mach_msg_overwrite_trap");
	darwin_sysent_set(DARWIN_MACH_BASE + 46, mach_darwin_pid_for_task, 2,
	    "pid_for_task");
	darwin_sysent_set(DARWIN_MACH_BASE + 47, darwin_mach_msg2, 8,
	    "mach_msg2_trap");
	darwin_sysent_set(DARWIN_MACH_BASE + 100, darwin_iokit_trap, 8,
	    "iokit_user_client_trap");
	darwin_sysent_set(DARWIN_MACH_BASE + 70,
	    mach_darwin_host_create_mach_voucher, 4,
	    "host_create_mach_voucher_trap");
	darwin_sysent_set(DARWIN_MACH_BASE + 72,
	    mach_darwin_voucher_extract_attr_recipe, 4,
	    "mach_voucher_extract_attr_recipe_trap");
	darwin_sysent_set(372, darwin_thread_selfid, 0, "thread_selfid");
	darwin_sysent_set(65, darwin_msync, 3, "msync");
	darwin_sysent_set(405, darwin_msync, 3, "msync_nocancel");
	darwin_sysent_set(78, darwin_mincore, 3, "mincore");
	darwin_sysent_set(38, darwin_crossarch_trap, 1, "crossarch_trap");

	/* darwin_file.c: different flags, structures or semantics */
	darwin_sysent_set(5, darwin_open, 3, "open");
	darwin_sysent_set(216, darwin_open_dprotected_np, 5,
	    "open_dprotected_np");
	darwin_sysent_set(218, darwin_openat_dprotected_np, 6,
	    "openat_dprotected_np");
	darwin_sysent_set(348, darwin_pthread_chdir, 1, "__pthread_chdir");
	darwin_sysent_set(349, darwin_pthread_fchdir, 1, "__pthread_fchdir");
	darwin_sysent_set(398, darwin_open, 3, "open_nocancel");
	darwin_sysent_set(463, darwin_openat, 4, "openat");
	darwin_sysent_set(464, darwin_openat, 4, "openat_nocancel");
	darwin_sysent_set(338, darwin_stat64, 2, "stat64");
	darwin_sysent_set(339, darwin_fstat64, 2, "fstat64");
	darwin_sysent_set(340, darwin_lstat64, 2, "lstat64");
	darwin_sysent_set(470, darwin_fstatat64, 4, "fstatat64");
	darwin_sysent_set(197, darwin_mmap, 6, "mmap");
	darwin_sysent_set(74, darwin_mprotect, 3, "mprotect");
	darwin_sysent_set(75, darwin_madvise, 3, "madvise");
	darwin_sysent_set(92, darwin_fcntl, 3, "fcntl");
	darwin_sysent_set(406, darwin_fcntl, 3, "fcntl_nocancel");
	darwin_sysent_set(116, darwin_gettimeofday, 3, "gettimeofday");
	darwin_sysent_set(194, darwin_getrlimit, 2, "getrlimit");
	darwin_sysent_set(195, darwin_setrlimit, 2, "setrlimit");
	darwin_sysent_set(500, darwin_getentropy, 2, "getentropy");
	darwin_sysent_set(550, darwin_map_with_linking_np, 4,
	    "map_with_linking_np");
	darwin_sysent_set(180, darwin_kdebug_trace, 5, "kdebug_trace");
	darwin_sysent_set(460, darwin_necp_match_policy, 3,
	    "necp_match_policy");
	darwin_sysent_set(501, darwin_necp_open, 1, "necp_open");
	darwin_sysent_set(502, darwin_necp_client_action, 6,
	    "necp_client_action");
	darwin_sysent_set(42, darwin_pipe, 0, "pipe");
	darwin_sysent_set(169, darwin_csops, 4, "csops");
	darwin_sysent_set(170, darwin_csops_audittoken, 5, "csops_audittoken");
	darwin_sysent_set(381, darwin_mac_syscall, 3, "__mac_syscall");
	darwin_sysent_set(282, darwin_chmod_extended, 5, "chmod_extended");
	darwin_sysent_set(283, darwin_fchmod_extended, 5, "fchmod_extended");

	/* mach_audit.c (mach.ko): audit sessions */
	darwin_sysent_set(351, mach_darwin_auditon, 3, "auditon");
	darwin_sysent_set(353, mach_darwin_getauid, 1, "getauid");
	darwin_sysent_set(354, mach_darwin_setauid, 1, "setauid");
	darwin_sysent_set(357, mach_darwin_getaudit_addr, 2, "getaudit_addr");
	darwin_sysent_set(358, mach_darwin_setaudit_addr, 2, "setaudit_addr");
	darwin_sysent_set(428, mach_darwin_audit_session_self, 0,
	    "audit_session_self");
	darwin_sysent_set(429, mach_darwin_audit_session_join, 1,
	    "audit_session_join");
	darwin_sysent_set(432, mach_darwin_audit_session_port, 2,
	    "audit_session_port");
	darwin_sysent_set(499, mach_darwin_work_interval_ctl, 4,
	    "work_interval_ctl");
	darwin_sysent_set(483, darwin_csrctl, 3, "csrctl");
	darwin_sysent_set(142, darwin_gethostuuid, 2, "gethostuuid");
	darwin_sysent_set(266, darwin_shm_open, 3, "shm_open");
	darwin_sysent_set(267, darwin_shm_unlink, 1, "shm_unlink");
	darwin_sysent_set(268, darwin_sem_open, 4, "sem_open");
	darwin_sysent_set(269, darwin_sem_close, 1, "sem_close");
	darwin_sysent_set(270, darwin_sem_unlink, 1, "sem_unlink");
	darwin_sysent_set(271, darwin_sem_wait, 1, "sem_wait");
	darwin_sysent_set(272, darwin_sem_trywait, 1, "sem_trywait");
	darwin_sysent_set(273, darwin_sem_post, 1, "sem_post");
	darwin_sysent_set(420, darwin_sem_wait, 1, "sem_wait_nocancel");
	darwin_sysent_set(427, darwin_fsgetpath, 4, "fsgetpath");
	darwin_sysent_set(159, darwin_unmount, 2, "unmount");
	darwin_sysent_set(167, darwin_mount, 4, "mount");
	darwin_sysent_set(242, darwin_fsctl, 4, "fsctl");
	darwin_sysent_set(446, darwin_proc_rlimit_control, 3,
	    "proc_rlimit_control");
	darwin_sysent_set(322, darwin_iopolicysys, 2, "iopolicysys");
	darwin_sysent_set(440, darwin_memorystatus_control, 5,
	    "memorystatus_control");
	darwin_sysent_set(293, darwin_identitysvc, 2, "identitysvc");
	darwin_sysent_set(494, darwin_persona, 6, "persona");
	darwin_sysent_set(245, darwin_ffsctl, 4, "ffsctl");
	darwin_sysent_set(220, darwin_getattrlist, 5, "getattrlist");
	darwin_sysent_set(228, darwin_fgetattrlist, 5, "fgetattrlist");
	darwin_sysent_set(476, darwin_getattrlistat, 6, "getattrlistat");
	darwin_sysent_set(461, darwin_getattrlistbulk, 5, "getattrlistbulk");
	darwin_sysent_set(34, darwin_chflags, 2, "chflags");
	darwin_sysent_set(35, darwin_fchflags, 2, "fchflags");
	darwin_sysent_set(221, darwin_setattrlist, 5, "setattrlist");
	darwin_sysent_set(229, darwin_fsetattrlist, 5, "fsetattrlist");
	darwin_sysent_set(524, darwin_setattrlistat, 6, "setattrlistat");
	darwin_sysent_set(489, darwin_mremap_encrypted, 5, "mremap_encrypted");
	darwin_sysent_set(344, darwin_getdirentries64, 4, "getdirentries64");
	darwin_sysent_set(430, darwin_fileport_makeport, 2, "fileport_makeport");
	darwin_sysent_set(431, darwin_fileport_makefd, 1, "fileport_makefd");
	darwin_sysent_set(345, darwin_statfs64, 2, "statfs64");
	darwin_sysent_set(346, darwin_fstatfs64, 2, "fstatfs64");
	darwin_sysent_set(347, darwin_getfsstat64, 3, "getfsstat64");
	darwin_sysent_set(284, darwin_access_extended, 4, "access_extended");
	darwin_sysent_set(128, darwin_rename, 2, "rename");
	darwin_sysent_set(465, darwin_renameat, 4, "renameat");
	darwin_sysent_set(488, darwin_renameatx_np, 5, "renameatx_np");
	darwin_sysent_set(466, darwin_faccessat, 4, "faccessat");
	darwin_sysent_set(467, darwin_fchmodat, 4, "fchmodat");
	darwin_sysent_set(468, darwin_fchownat, 5, "fchownat");
	darwin_sysent_set(471, darwin_linkat, 5, "linkat");
	darwin_sysent_set(472, darwin_unlinkat, 3, "unlinkat");
	darwin_sysent_set(473, darwin_readlinkat, 4, "readlinkat");
	darwin_sysent_set(474, darwin_symlinkat, 3, "symlinkat");
	darwin_sysent_set(136, darwin_mkdir, 2, "mkdir");
	darwin_sysent_set(475, darwin_mkdirat, 3, "mkdirat");
	darwin_sysent_set(138, darwin_utimes, 2, "utimes");
	darwin_sysent_set(139, darwin_futimes, 2, "futimes");
	darwin_sysent_set(341, darwin_stat64_extended, 4, "stat64_extended");
	darwin_sysent_set(342, darwin_lstat64_extended, 4, "lstat64_extended");
	darwin_sysent_set(343, darwin_fstat64_extended, 4, "fstat64_extended");
	darwin_sysent_set(286, darwin_gettid, 2, "gettid");
	darwin_sysent_set(394, darwin_pselect, 6, "pselect");
	darwin_sysent_set(395, darwin_pselect, 6, "pselect_nocancel");
	/* darwin_xattr.c */
	darwin_sysent_set(234, darwin_getxattr, 6, "getxattr");
	darwin_sysent_set(235, darwin_fgetxattr, 6, "fgetxattr");
	darwin_sysent_set(236, darwin_setxattr, 6, "setxattr");
	darwin_sysent_set(237, darwin_fsetxattr, 6, "fsetxattr");
	darwin_sysent_set(238, darwin_removexattr, 3, "removexattr");
	darwin_sysent_set(239, darwin_fremovexattr, 3, "fremovexattr");
	darwin_sysent_set(240, darwin_listxattr, 4, "listxattr");
	darwin_sysent_set(241, darwin_flistxattr, 4, "flistxattr");
	darwin_sysent_set(191, darwin_pathconf, 2, "pathconf");
	darwin_sysent_set(192, darwin_fpathconf, 2, "fpathconf");
	darwin_sysent_set(93, darwin_select, 5, "select");
	darwin_sysent_set(407, darwin_select, 5, "select_nocancel");
	/* darwin_ioctl.c */
	darwin_sysent_set(54, darwin_ioctl, 3, "ioctl");
	/* darwin_socket.c */
	darwin_sysent_set(97, darwin_socket, 3, "socket");
	darwin_sysent_set(135, darwin_socketpair, 4, "socketpair");
	darwin_sysent_set(104, darwin_bind, 3, "bind");
	darwin_sysent_set(98, darwin_connect, 3, "connect");
	darwin_sysent_set(447, darwin_connectx, 8, "connectx");
	darwin_sysent_set(409, darwin_connect, 3, "connect_nocancel");
	darwin_sysent_set(30, darwin_accept, 3, "accept");
	darwin_sysent_set(404, darwin_accept, 3, "accept_nocancel");
	darwin_sysent_set(32, darwin_getsockname, 3, "getsockname");
	darwin_sysent_set(31, darwin_getpeername, 3, "getpeername");
	darwin_sysent_set(133, darwin_sendto, 6, "sendto");
	darwin_sysent_set(413, darwin_sendto, 6, "sendto_nocancel");
	darwin_sysent_set(29, darwin_recvfrom, 6, "recvfrom");
	darwin_sysent_set(403, darwin_recvfrom, 6, "recvfrom_nocancel");
	darwin_sysent_set(28, darwin_sendmsg, 3, "sendmsg");
	darwin_sysent_set(402, darwin_sendmsg, 3, "sendmsg_nocancel");
	darwin_sysent_set(27, darwin_recvmsg, 3, "recvmsg");
	darwin_sysent_set(401, darwin_recvmsg, 3, "recvmsg_nocancel");
	darwin_sysent_set(105, darwin_setsockopt, 5, "setsockopt");
	darwin_sysent_set(118, darwin_getsockopt, 5, "getsockopt");
	/* darwin_proc.c */
	darwin_sysent_set(48, darwin_sigprocmask, 3, "sigprocmask");
	darwin_sysent_set(520, darwin_terminate_with_payload, 7,
	    "terminate_with_payload");
	darwin_sysent_set(521, darwin_abort_with_payload, 6,
	    "abort_with_payload");
	darwin_sysent_set(336, darwin_proc_info, 6, "proc_info");
	darwin_sysent_set(545, darwin_proc_info_extended_id, 8,
	    "proc_info_extended_id");
	darwin_sysent_set(2, darwin_fork, 0, "fork");
	darwin_sysent_set(66, darwin_vfork, 0, "vfork");
	darwin_sysent_set(7, darwin_wait4, 4, "wait4");
	darwin_sysent_set(400, darwin_wait4, 4, "wait4_nocancel");
	darwin_sysent_set(117, darwin_getrusage, 2, "getrusage");
	darwin_sysent_set(52, darwin_sigpending, 1, "sigpending");
	darwin_sysent_set(111, darwin_sigsuspend, 1, "sigsuspend");
	darwin_sysent_set(410, darwin_sigsuspend, 1, "sigsuspend_nocancel");
	darwin_sysent_set(83, darwin_setitimer, 3, "setitimer");
	darwin_sysent_set(86, darwin_getitimer, 2, "getitimer");
	darwin_sysent_set(55, darwin_reboot, 2, "reboot");
	darwin_sysent_set(454, darwin_system_override, 2, "system_override");
	darwin_sysent_set(20, darwin_getpid, 0, "getpid");
	darwin_sysent_set(39, darwin_getppid, 0, "getppid");
	darwin_sysent_set(37, darwin_kill, 3, "kill");
	darwin_sysent_set(26, darwin_ptrace, 4, "ptrace");
	darwin_sysent_set(173, darwin_waitid, 4, "waitid");
	darwin_sysent_set(416, darwin_waitid, 4, "waitid_nocancel");
	/* darwin_spawn.c */
	darwin_sysent_set(244, darwin_posix_spawn, 5, "posix_spawn");
	/* darwin_sysctl.c */
	darwin_sysent_set(202, darwin_sysctl, 6, "sysctl");
	darwin_sysent_set(274, darwin_sysctlbyname, 6, "sysctlbyname");
	/* darwin_pthread.c */
	darwin_sysent_set(366, darwin_bsdthread_register, 6,
	    "bsdthread_register");
	darwin_sysent_set(478, darwin_bsdthread_ctl, 4, "bsdthread_ctl");
	darwin_sysent_set(46, darwin_sigaction, 3, "sigaction");
	darwin_sysent_set(184, darwin_sigreturn, 3, "sigreturn");
	/* darwin_psynch_glue.c */
	darwin_sysent_set(297, darwin_psynch_rw_longrdlock, 5,
	    "psynch_rw_longrdlock");
	darwin_sysent_set(298, darwin_psynch_rw_yieldwrlock, 5,
	    "psynch_rw_yieldwrlock");
	darwin_sysent_set(299, darwin_psynch_rw_nothing, 5,
	    "psynch_rw_downgrade");
	darwin_sysent_set(300, darwin_psynch_rw_nothing, 5,
	    "psynch_rw_upgrade");
	darwin_sysent_set(301, darwin_psynch_mutexwait, 5, "psynch_mutexwait");
	darwin_sysent_set(302, darwin_psynch_mutexdrop, 5, "psynch_mutexdrop");
	darwin_sysent_set(303, darwin_psynch_cvbroad, 7, "psynch_cvbroad");
	darwin_sysent_set(304, darwin_psynch_cvsignal, 8, "psynch_cvsignal");
	darwin_sysent_set(305, darwin_psynch_cvwait, 8, "psynch_cvwait");
	darwin_sysent_set(306, darwin_psynch_rw_rdlock, 5, "psynch_rw_rdlock");
	darwin_sysent_set(307, darwin_psynch_rw_wrlock, 5, "psynch_rw_wrlock");
	darwin_sysent_set(308, darwin_psynch_rw_unlock, 5, "psynch_rw_unlock");
	darwin_sysent_set(309, darwin_psynch_rw_unlock2, 5,
	    "psynch_rw_unlock2");
	darwin_sysent_set(312, darwin_psynch_cvclrprepost, 7,
	    "psynch_cvclrprepost");
	/* darwin_kevent.c */
	darwin_sysent_set(362, darwin_kqueue, 0, "kqueue");
	darwin_sysent_set(443, darwin_kqueue, 2, "guarded_kqueue_np");
	darwin_sysent_set(441, darwin_guarded_open_np, 5, "guarded_open_np");
	darwin_sysent_set(442, darwin_guarded_close_np, 2, "guarded_close_np");
	darwin_sysent_set(444, darwin_change_fdguard_np, 6,
	    "change_fdguard_np");
	darwin_sysent_set(484, darwin_guarded_open_dprotected_np, 7,
	    "guarded_open_dprotected_np");
	darwin_sysent_set(485, darwin_guarded_write_np, 4, "guarded_write_np");
	darwin_sysent_set(486, darwin_guarded_pwrite_np, 5,
	    "guarded_pwrite_np");
	darwin_sysent_set(487, darwin_guarded_writev_np, 4,
	    "guarded_writev_np");
	darwin_sysent_set(294, darwin_shared_region_check_np, 1,
	    "shared_region_check_np");
	darwin_sysent_set(536, darwin_shared_region_map_and_slide_2_np, 4,
	    "shared_region_map_and_slide_2_np");
	darwin_sysent_set(458, darwin_coalition, 3, "coalition");
	darwin_sysent_set(459, darwin_coalition_info, 4, "coalition_info");
	darwin_sysent_set(532, darwin_coalition_ledger, 4, "coalition_ledger");
	darwin_sysent_set(363, darwin_kevent, 6, "kevent");
	darwin_sysent_set(369, darwin_kevent64, 7, "kevent64");
	darwin_sysent_set(374, darwin_kevent_qos, 8, "kevent_qos");
	darwin_sysent_set(375, darwin_kevent_id, 8, "kevent_id");
	darwin_sysent_set(530, darwin_kqueue_workloop_ctl, 4,
	    "kqueue_workloop_ctl");
	darwin_sysent_set(DARWIN_MACH_BASE + 61, darwin_thread_switch, 3,
	    "thread_switch");
	/* swtch_pri(pri) and swtch(): the same, swtch without the priority */
	darwin_sysent_set(DARWIN_MACH_BASE + 59, darwin_swtch_pri, 1, "swtch_pri");
	darwin_sysent_set(DARWIN_MACH_BASE + 60, darwin_swtch_pri, 0, "swtch");
	darwin_sysent_set(367, darwin_workq_open, 0, "workq_open");
	darwin_sysent_set(368, darwin_workq_kernreturn, 4, "workq_kernreturn");
	darwin_sysent_set(360, darwin_bsdthread_create, 5, "bsdthread_create");
	darwin_sysent_set(361, darwin_bsdthread_terminate, 4,
	    "bsdthread_terminate");
	darwin_sysent_set(328, darwin_pthread_kill, 2, "__pthread_kill");
	darwin_sysent_set(331, darwin_disable_threadsignal, 1,
	    "__disable_threadsignal");
	darwin_sysent_set(332, darwin_pthread_markcancel, 1,
	    "__pthread_markcancel");
	darwin_sysent_set(333, darwin_pthread_canceled, 1, "__pthread_canceled");
	darwin_cancel_init();
	darwin_sysent_set(285, darwin_settid, 2, "settid");
	/* darwin_ulock.c */
	darwin_sysent_set(515, darwin_ulock_wait, 4, "ulock_wait");
	darwin_sysent_set(516, darwin_ulock_wake, 3, "ulock_wake");
	darwin_sysent_set(544, darwin_ulock_wait2, 5, "ulock_wait2");
	/* per-thread mask: FreeBSD's sigprocmask is per thread already */
	darwin_sysent_set(329, darwin_sigprocmask, 3, "__pthread_sigmask");
	darwin_sysent_set(DARWIN_MACH_BASE + 10, darwin_mach_vm_allocate, 4,
	    "_kernelrpc_mach_vm_allocate_trap");
	darwin_sysent_set(DARWIN_MACH_BASE + 11, darwin_mach_vm_purgable_control,
	    4, "_kernelrpc_mach_vm_purgable_control_trap");
	darwin_sysent_set(DARWIN_MACH_BASE + 12, darwin_mach_vm_deallocate, 3,
	    "_kernelrpc_mach_vm_deallocate_trap");
	darwin_sysent_set(DARWIN_MACH_BASE + 14, darwin_mach_vm_protect, 5,
	    "_kernelrpc_mach_vm_protect_trap");
	darwin_sysent_set(DARWIN_MACH_BASE + 15, darwin_mach_vm_map, 6,
	    "_kernelrpc_mach_vm_map_trap");
	/* Mach semaphores, from mach.ko (mach_semaphore.c) */
	darwin_sysent_set(DARWIN_MACH_BASE + 33, sys_semaphore_signal_trap, 1,
	    "semaphore_signal_trap");
	darwin_sysent_set(DARWIN_MACH_BASE + 34, sys_semaphore_signal_all_trap,
	    1, "semaphore_signal_all_trap");
	darwin_sysent_set(DARWIN_MACH_BASE + 35,
	    sys_semaphore_signal_thread_trap, 2, "semaphore_signal_thread_trap");
	darwin_sysent_set(DARWIN_MACH_BASE + 36, sys_semaphore_wait_trap, 1,
	    "semaphore_wait_trap");
	darwin_sysent_set(DARWIN_MACH_BASE + 37, sys_semaphore_wait_signal_trap,
	    2, "semaphore_wait_signal_trap");
	darwin_sysent_set(DARWIN_MACH_BASE + 38, sys_semaphore_timedwait_trap,
	    3, "semaphore_timedwait_trap");
	darwin_sysent_set(DARWIN_MACH_BASE + 39,
	    sys_semaphore_timedwait_signal_trap, 4,
	    "semaphore_timedwait_signal_trap");
	/* Mach timer ports, from mach.ko (mach_mk_timer.c) */
	darwin_sysent_set(DARWIN_MACH_BASE + 91, mach_mk_timer_create, 0,
	    "mk_timer_create_trap");
	darwin_sysent_set(DARWIN_MACH_BASE + 92, mach_mk_timer_destroy, 1,
	    "mk_timer_destroy_trap");
	darwin_sysent_set(DARWIN_MACH_BASE + 93, mach_mk_timer_arm, 2,
	    "mk_timer_arm_trap");
	darwin_sysent_set(DARWIN_MACH_BASE + 94, mach_mk_timer_cancel, 2,
	    "mk_timer_cancel_trap");
	darwin_sysent_set(DARWIN_MACH_BASE + 95, mach_mk_timer_arm_leeway, 4,
	    "mk_timer_arm_leeway_trap");
	darwin_sysent_set(334, darwin_semwait_signal, 6, "__semwait_signal");
	darwin_sysent_set(423, darwin_semwait_signal, 6,
	    "__semwait_signal_nocancel");
	for (i = 0; i < nitems(darwin_same_abi); i++) {
		darwin_sysent[darwin_same_abi[i].darwin] =
		    sysent[darwin_same_abi[i].freebsd];
		darwin_sysent[darwin_same_abi[i].darwin].sy_thrcnt =
		    SY_THR_STATIC;
		darwin_syscallnames[darwin_same_abi[i].darwin] =
		    darwin_same_abi[i].name;
	}
	nmach = 0;
	for (i = 0; i < nitems(darwin_mach_traps); i++) {
		slot = darwin_mach_slot(darwin_mach_traps[i].mach);
		if (slot <= 0 || slot >= SYS_MAXSYSCALL)
			continue;
		darwin_sysent[DARWIN_MACH_BASE + darwin_mach_traps[i].trap] =
		    sysent[slot];
		/* mach.ko can't unload before darwin.ko (MODULE_DEPEND). */
		darwin_sysent[DARWIN_MACH_BASE + darwin_mach_traps[i].trap].
		    sy_thrcnt = SY_THR_STATIC;
		darwin_syscallnames[DARWIN_MACH_BASE +
		    darwin_mach_traps[i].trap] = darwin_mach_traps[i].name;
		nmach++;
	}
	/* xnu's request_notification has a target first: wrap mach.ko's */
	if (darwin_sysent[DARWIN_MACH_BASE + 77].sy_call !=
	    darwin_nosys_sysent.sy_call) {
		darwin_mach_request_notification =
		    darwin_sysent[DARWIN_MACH_BASE + 77].sy_call;
		darwin_sysent_set(DARWIN_MACH_BASE + 77,
		    darwin_request_notification_trap, 7,
		    "_kernelrpc_mach_port_request_notification_trap");
	}
	/* the calls that take paths, by their numbers (darwin_resolve_prefix) */
	for (i = 0; i < nitems(darwin_path_calls); i++) {
		int n;

		for (n = 1; n < DARWIN_MACH_BASE; n++)
			if (darwin_syscallnames[n] != NULL &&
			    strcmp(darwin_syscallnames[n],
			    darwin_path_calls[i].name) == 0)
				darwin_path_args[n] = darwin_path_calls[i].args;
	}
	if (nmach == 0)
		printf("darwin: no Mach traps (kernel without options "
		    "COMPAT_MACH?)\n");
	else if (bootverbose || darwin_debug)
		printf("darwin: %d BSD syscalls, %d Mach traps\n",
		    (int)nitems(darwin_same_abi), nmach);
	return (0);
}

void
darwin_sysvec_fini(void)
{
}
