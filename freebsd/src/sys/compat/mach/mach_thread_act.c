/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * The thread_act subsystem (thread_act_server.c, generated from
 * sys/sys/mach/thread_act.defs): thread state, suspension, thread_info and
 * thread exception ports, written for darwin.ko's processes to xnu's
 * behavior (osfmk/kern/thread_act.c, osfmk/arm64/status.c,
 * osfmk/kern/ipc_tt.c, osfmk/kern/thread.c). Layouts and constants were
 * checked against the SDK with tools/wow/darwin/test/constprobe.sh
 * (machstate).
 *
 * A Mach thread here has no reference count (thread_deallocate is empty)
 * and lives as long as its FreeBSD thread, so every routine goes from the
 * thread_t to a (pid, tid) and finds the FreeBSD thread again with tdfind(),
 * which also holds its process locked.
 *
 * Suspension. FreeBSD has no per-thread suspend outside ptrace, so this
 * keeps xnu's: a count per thread (ith_suspend); while it is above 0 the
 * thread, on its way back to user mode, waits in an AST (TDA_MOD1, before
 * signals are delivered, so the user state it shows is the interrupted
 * one). The wait polls (my choice: every 100 ms) for what must still get
 * through: process exit, a stop, single threading and SIGKILL; it leaves,
 * lets those run, and comes back. A thread blocked in the kernel is already
 * stopped as far as its user state goes (xnu counts a waiting thread as
 * stopped too); it parks when it heads back to user mode.
 */

/*
 * mach.ko force-includes compat_shim.h before opt_global.h, so
 * machine/ucontext.h has been read without COMPAT_FREEBSD32 by now, and
 * machine/vfp.h's freebsd32 prototypes (reached through machine/pcb.h)
 * would lack their type. Nothing here is 32-bit, and no structure used
 * (thread, pcb, trapframe) changes with the option.
 */
#undef	COMPAT_FREEBSD32

#include <sys/cdefs.h>
#include <sys/types.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/mutex.h>
#include <sys/proc.h>
#include <sys/reg.h>
#include <sys/resourcevar.h>
#include <sys/rwlock.h>
#include <sys/sched.h>
#include <sys/signalvar.h>
#include <sys/smp.h>
#include <sys/ucontext.h>

#include <machine/armreg.h>
#include <machine/frame.h>
#include <machine/pcb.h>
#ifdef VFP
#include <machine/vfp.h>
#endif

#include <sys/mach/mach_types.h>
#include <sys/mach/mach_abstime.h>
#include <sys/mach/kern_return.h>
#include <sys/mach/ipc/ipc_port.h>
#include <sys/mach/ipc/ipc_space.h>
#include <sys/mach/ipc/ipc_object.h>
#include <sys/mach/ipc_kobject.h>
#include <sys/mach/task.h>
#include <sys/mach/thread.h>

uint64_t (*mach_thread_dispatch_qaddr_hook)(struct proc *p,
    uint64_t thread_handle);

static struct mtx mach_susp_mtx;

/* ---- arm64 thread state (SDK mach/arm/_structs.h, thread_status.h) ---- */

#define	D_ARM_THREAD_STATE		1	/* unified */
#define	D_ARM_THREAD_STATE64		6
#define	D_ARM_EXCEPTION_STATE64		7
#define	D_ARM_DEBUG_STATE64		15
#define	D_ARM_NEON_STATE64		17

struct d_arm_thread_state64 {
	uint64_t	x[29];
	uint64_t	fp;
	uint64_t	lr;
	uint64_t	sp;
	uint64_t	pc;
	uint32_t	cpsr;
	uint32_t	flags;
#define	D_THREAD_STATE64_NO_PTRAUTH	0x1
};
CTASSERT(sizeof(struct d_arm_thread_state64) == 272);	/* count 68 */

struct d_arm_unified_thread_state {
	uint32_t	flavor;		/* arm_state_hdr_t */
	uint32_t	count;
	struct d_arm_thread_state64 ts_64;
};
CTASSERT(sizeof(struct d_arm_unified_thread_state) == 280);	/* 70 */

struct d_arm_neon_state64 {
	__uint128_t	q[32];
	uint32_t	fpsr;
	uint32_t	fpcr;
};
CTASSERT(sizeof(struct d_arm_neon_state64) == 528);	/* count 132 */

struct d_arm_exception_state64 {
	uint64_t	far;
	uint32_t	esr;
	uint32_t	exception;
};
CTASSERT(sizeof(struct d_arm_exception_state64) == 16);	/* count 4 */

struct d_arm_debug_state64 {
	uint64_t	bvr[16];
	uint64_t	bcr[16];
	uint64_t	wvr[16];
	uint64_t	wcr[16];
	uint64_t	mdscr_el1;
};
CTASSERT(sizeof(struct d_arm_debug_state64) == 520);	/* count 130 */

#define	D_COUNT(s)	((mach_msg_type_number_t)(sizeof(s) / sizeof(natural_t)))
/* xnu osfmk/arm64/proc_reg.h: PSR64_USER_MASK is NZCV */
#define	D_PSR64_NZCV	0xf0000000u

/* ---- finding the FreeBSD thread ---- */

/* The FreeBSD thread of a Mach thread, with its process locked; or NULL. */
static struct thread *
mach_act_td(thread_act_t act)
{
	struct thread *td;
	lwpid_t tid;
	pid_t pid;

	if (act == THREAD_NULL)
		return (NULL);
	act_lock(act);
	td = act->ith_td;
	if (td != NULL) {
		tid = td->td_tid;
		pid = td->td_proc->p_pid;
	}
	act_unlock(act);
	if (td == NULL)
		return (NULL);
	td = tdfind(tid, pid);		/* returns with the proc locked */
	if (td != NULL && mach_td_thread(td) != act) {
		PROC_UNLOCK(td->td_proc);
		td = NULL;
	}
	return (td);
}

/* ---- suspension ---- */

static bool
mach_susp_must_leave(struct thread *td)
{
	struct proc *p = td->td_proc;

	return ((p->p_flag & (P_WEXIT | P_SINGLE_EXIT)) != 0 ||
	    P_SHOULDSTOP(p) || td_ast_pending(td, TDA_SUSPEND) ||
	    SIGISMEMBER(td->td_sigqueue.sq_signals, SIGKILL) ||
	    SIGISMEMBER(p->p_sigqueue.sq_signals, SIGKILL));
}

/* TDA_MOD1: wait while the thread is suspended. */
static void
mach_susp_ast(struct thread *td, int tda __unused)
{
	thread_t act = mach_td_thread(td);

	if (act == THREAD_NULL)
		return;
	mtx_lock(&mach_susp_mtx);
	while (act->ith_suspend > 0) {
		if (mach_susp_must_leave(td)) {
			/* let it stop or die; park again afterwards */
			if ((td->td_proc->p_flag & P_WEXIT) == 0)
				ast_sched(td, TDA_MOD1);
			break;
		}
		if (!act->ith_parked) {
			act->ith_parked = 1;
			wakeup(&act->ith_parked);
		}
		msleep(&act->ith_suspend, &mach_susp_mtx, PPAUSE, "machsusp",
		    hz / 10);
	}
	act->ith_parked = 0;
	mtx_unlock(&mach_susp_mtx);
}

/* The count goes up; the thread stops at user return, not yet. */
static void
mach_susp_hold(thread_act_t act, struct thread *td)
{

	mtx_lock(&mach_susp_mtx);
	if (act->ith_suspend++ == 0)
		ast_sched(td, TDA_MOD1);
	mtx_unlock(&mach_susp_mtx);
}

static kern_return_t
mach_susp_release(thread_act_t act)
{

	mtx_lock(&mach_susp_mtx);
	if (act->ith_suspend == 0) {
		mtx_unlock(&mach_susp_mtx);
		return (KERN_FAILURE);	/* xnu thread_resume: not suspended */
	}
	if (--act->ith_suspend == 0)
		wakeup(&act->ith_suspend);
	mtx_unlock(&mach_susp_mtx);
	return (KERN_SUCCESS);
}

/*
 * Wait until act's user state holds still: it waits in the suspension AST,
 * or it is blocked in the kernel; or, with offcpu, it only doesn't run now
 * (xnu thread_wait(thread, FALSE)). The caller holds a suspension (so it
 * cannot head back to user mode without parking). 0, or ESRCH if the
 * thread went away.
 *
 * A thread that runs is poked, or it would see the AST at the next tick
 * only, and usually stops within microseconds: look again at once for a
 * while, then sleep between looks.
 */
#define	MACH_STOP_SPINS		50	/* of 1 us */

static int
mach_act_wait_stopped(thread_act_t act, lwpid_t tid, pid_t pid, bool offcpu)
{
	struct thread *td;
	bool stopped;
	int n;

	for (n = 0;; n++) {
		td = tdfind(tid, pid);
		if (td == NULL || mach_td_thread(td) != act) {
			if (td != NULL)
				PROC_UNLOCK(td->td_proc);
			return (ESRCH);
		}
		thread_lock(td);
		stopped = offcpu ? !TD_IS_RUNNING(td) : TD_IS_INHIBITED(td);
		if (TD_IS_RUNNING(td) && (n == 0 || n >= MACH_STOP_SPINS))
			forward_signal(td);
		thread_unlock(td);
		/* (act may be gone once its process is unlocked) */
		mtx_lock(&mach_susp_mtx);
		PROC_UNLOCK(td->td_proc);
		if (stopped || act->ith_parked) {
			mtx_unlock(&mach_susp_mtx);
			return (0);
		}
		if (n >= MACH_STOP_SPINS)
			msleep(&act->ith_parked, &mach_susp_mtx, PPAUSE,
			    "machstop", 1);
		mtx_unlock(&mach_susp_mtx);
		if (n < MACH_STOP_SPINS)
			DELAY(1);
	}
}

/*
 * It returns when the thread has stopped, as in xnu, and programs count on
 * it: the scavenger of WebKit's allocator suspends a thread, then takes the
 * free slots of its cache back. A thread that still ran allocated from them,
 * and a later free found a slot nobody had allocated: "Alloc bit not set",
 * a trap (Safari, WebKit's GPU process).
 */
kern_return_t
thread_suspend(thread_act_t act)
{
	struct thread *td;
	lwpid_t tid;
	pid_t pid;
	bool self;

	if ((td = mach_act_td(act)) == NULL)
		return (KERN_INVALID_ARGUMENT);
	self = td == curthread;
	tid = td->td_tid;
	pid = td->td_proc->p_pid;
	mach_susp_hold(act, td);
	PROC_UNLOCK(td->td_proc);
	if (!self)	/* (one that ended meanwhile has stopped, too) */
		(void)mach_act_wait_stopped(act, tid, pid, true);
	return (KERN_SUCCESS);
}

kern_return_t
thread_resume(thread_act_t act)
{
	struct thread *td;

	if ((td = mach_act_td(act)) == NULL)
		return (KERN_INVALID_ARGUMENT);
	PROC_UNLOCK(td->td_proc);
	return (mach_susp_release(act));
}

/* ---- thread state ---- */

static void
mach_state64_get(struct thread *td, struct d_arm_thread_state64 *ts)
{
	struct trapframe *tf = td->td_frame;

	memset(ts, 0, sizeof(*ts));
	memcpy(ts->x, tf->tf_x, sizeof(ts->x));	/* x0..x28 */
	ts->fp = tf->tf_x[29];
	ts->lr = tf->tf_lr;
	ts->sp = tf->tf_sp;
	ts->pc = tf->tf_elr;
	ts->cpsr = (uint32_t)tf->tf_spsr;
	/*
	 * xnu signs fp, lr, sp and pc for an arm64e reader, which checks
	 * them; these aren't signed, which the flag says.  Without it
	 * JavaScriptCore's collector, reading the stack pointer of a thread
	 * it had suspended, was killed (App Store, Books, Games).
	 */
	ts->flags = D_THREAD_STATE64_NO_PTRAUTH;
}

/* xnu thread_state64_to_saved_state: NZCV from the caller, the rest kept. */
static void
mach_state64_set(struct thread *td, const struct d_arm_thread_state64 *ts)
{
	struct trapframe *tf = td->td_frame;

	memcpy(tf->tf_x, ts->x, sizeof(ts->x));
	tf->tf_x[29] = ts->fp;
	tf->tf_lr = ts->lr;
	tf->tf_sp = ts->sp;
	tf->tf_elr = ts->pc;
	tf->tf_spsr = (tf->tf_spsr & ~(uint64_t)D_PSR64_NZCV) |
	    (ts->cpsr & D_PSR64_NZCV);
}

static void
mach_neon_get(struct thread *td, struct d_arm_neon_state64 *ns)
{
	struct fpreg fp;

	memset(ns, 0, sizeof(*ns));
	fill_fpregs(td, &fp);
	memcpy(ns->q, fp.fp_q, sizeof(ns->q));
	ns->fpsr = fp.fp_sr;
	ns->fpcr = fp.fp_cr;
}

/* FreeBSD's set_fpcontext() steps: drop live VFP state, mark it started. */
static void
mach_neon_set(struct thread *td, const struct d_arm_neon_state64 *ns)
{
#ifdef VFP
	struct pcb *pcb = td->td_pcb;

	critical_enter();
	if (td == curthread)
		vfp_discard(td);
	memcpy(pcb->pcb_fpustate.vfp_regs, ns->q,
	    sizeof(pcb->pcb_fpustate.vfp_regs));
	pcb->pcb_fpustate.vfp_fpsr = ns->fpsr;
	pcb->pcb_fpustate.vfp_fpcr = ns->fpcr;
	pcb->pcb_fpflags |= PCB_FP_STARTED;
	critical_exit();
#endif
}

/*
 * Read or write one flavor of td's state. buf holds count natural_t's;
 * a get writes *countp. The thread is stopped or is curthread. Also used
 * by exception delivery (mach_exception.c) on the faulting thread.
 */
kern_return_t
mach_state_io(struct thread *td, int flavor, natural_t *buf,
    mach_msg_type_number_t *countp, bool set)
{
	union {
		struct d_arm_thread_state64 ts;
		struct d_arm_unified_thread_state uts;
		struct d_arm_neon_state64 ns;
		struct d_arm_exception_state64 es;
		struct d_arm_debug_state64 ds;
	} u;
	mach_msg_type_number_t need;
	int i;

	switch (flavor) {
	case D_ARM_THREAD_STATE64:
		need = D_COUNT(u.ts);
		break;
	case D_ARM_THREAD_STATE:
		need = D_COUNT(u.uts);
		break;
	case D_ARM_NEON_STATE64:
		need = D_COUNT(u.ns);
		break;
	case D_ARM_EXCEPTION_STATE64:
		need = D_COUNT(u.es);
		break;
	case D_ARM_DEBUG_STATE64:
		need = D_COUNT(u.ds);
		break;
	default:
		return (KERN_INVALID_ARGUMENT);
	}
	if (*countp < need)
		return (KERN_INVALID_ARGUMENT);
	if (set)
		memcpy(&u, buf, need * sizeof(natural_t));

	switch (flavor) {
	case D_ARM_THREAD_STATE64:
		if (set)
			mach_state64_set(td, &u.ts);
		else
			mach_state64_get(td, &u.ts);
		break;
	case D_ARM_THREAD_STATE:
		if (set) {
			if (u.uts.flavor != D_ARM_THREAD_STATE64 ||
			    u.uts.count != D_COUNT(u.ts))
				return (KERN_INVALID_ARGUMENT);
			mach_state64_set(td, &u.uts.ts_64);
		} else {
			u.uts.flavor = D_ARM_THREAD_STATE64;
			u.uts.count = D_COUNT(u.ts);
			mach_state64_get(td, &u.uts.ts_64);
		}
		break;
	case D_ARM_NEON_STATE64:
		if (set)
			mach_neon_set(td, &u.ns);
		else
			mach_neon_get(td, &u.ns);
		break;
	case D_ARM_EXCEPTION_STATE64:
		if (set)
			break;		/* xnu: accepted and ignored */
		u.es.far = td->td_frame->tf_far;
		u.es.esr = (uint32_t)td->td_frame->tf_esr;
		u.es.exception = 0;
		break;
	case D_ARM_DEBUG_STATE64:
		/*
		 * darwin.ko reports no hardware breakpoints or watchpoints
		 * (hw.optional.breakpoint/watchpoint 0), so this reads as all
		 * disabled and only an all-disabled state can be set (my
		 * choice, until debug registers are supported).
		 */
		if (set) {
			for (i = 0; i < 16; i++)
				if ((u.ds.bcr[i] | u.ds.wcr[i]) & 1)
					return (KERN_INVALID_ARGUMENT);
			break;
		}
		memset(&u.ds, 0, sizeof(u.ds));
		break;
	}
	if (!set) {
		memcpy(buf, &u, need * sizeof(natural_t));
		*countp = need;
	}
	return (KERN_SUCCESS);
}

static kern_return_t
mach_thread_state(thread_act_t act, int flavor, natural_t *buf,
    mach_msg_type_number_t *countp, bool set)
{
	struct thread *td;
	kern_return_t kr;
	lwpid_t tid;
	pid_t pid;

	if ((td = mach_act_td(act)) == NULL)
		return (KERN_INVALID_ARGUMENT);
	if (td == curthread) {
		PROC_UNLOCK(td->td_proc);
		return (mach_state_io(td, flavor, buf, countp, set));
	}
	/* xnu thread_get_state/set_state: hold the thread, stop it, act. */
	tid = td->td_tid;
	pid = td->td_proc->p_pid;
	mach_susp_hold(act, td);
	PROC_UNLOCK(td->td_proc);
	if (mach_act_wait_stopped(act, tid, pid, false) != 0) {
		(void)mach_susp_release(act);
		return (KERN_TERMINATED);
	}
	td = tdfind(tid, pid);
	if (td == NULL || mach_td_thread(td) != act) {
		if (td != NULL)
			PROC_UNLOCK(td->td_proc);
		(void)mach_susp_release(act);
		return (KERN_TERMINATED);
	}
	kr = mach_state_io(td, flavor, buf, countp, set);
	PROC_UNLOCK(td->td_proc);
	(void)mach_susp_release(act);
	return (kr);
}

kern_return_t
thread_get_state(thread_act_t act, thread_state_flavor_t flavor,
    thread_state_t state, mach_msg_type_number_t *countp)
{

	return (mach_thread_state(act, flavor, state, countp, false));
}

kern_return_t
thread_set_state(thread_act_t act, thread_state_flavor_t flavor,
    thread_state_t state, mach_msg_type_number_t count)
{

	return (mach_thread_state(act, flavor, state, &count, true));
}

/* xnu act_get_state/act_set_state: the same, under older names. */
kern_return_t
act_get_state(thread_act_t act, int flavor, thread_state_t state,
    mach_msg_type_number_t *countp)
{

	return (thread_get_state(act, flavor, state, countp));
}

kern_return_t
act_set_state(thread_act_t act, int flavor, thread_state_t state,
    mach_msg_type_number_t count)
{

	return (thread_set_state(act, flavor, state, count));
}

/* ---- thread_info (SDK mach/thread_info.h, policy.h) ---- */

#define	D_THREAD_BASIC_INFO		3
#define	D_THREAD_IDENTIFIER_INFO	4
#define	D_THREAD_PRECEDENCE_POLICY	3	/* thread_policy.h's */
#define	D_THREAD_SCHED_TIMESHARE_INFO	10
#define	D_POLICY_TIMESHARE		1
#define	D_BASEPRI_DEFAULT		31
#define	D_MAXPRI_USER			63
#define	D_TH_USAGE_SCALE		1000
#define	D_TH_STATE_RUNNING		1
#define	D_TH_STATE_STOPPED		2
#define	D_TH_STATE_WAITING		3
#define	D_TH_STATE_UNINTERRUPTIBLE	4

struct d_thread_basic_info {
	int32_t		user_time[2];		/* time_value_t: s, us */
	int32_t		system_time[2];
	int32_t		cpu_usage;
	int32_t		policy;
	int32_t		run_state;
	int32_t		flags;
	int32_t		suspend_count;
	int32_t		sleep_time;
};
CTASSERT(sizeof(struct d_thread_basic_info) == 40);	/* count 10 */

struct d_thread_identifier_info {
	uint64_t	thread_id;
	uint64_t	thread_handle;
	uint64_t	dispatch_qaddr;
};
CTASSERT(sizeof(struct d_thread_identifier_info) == 24);	/* count 6 */

struct d_policy_timeshare_info {
	int32_t		max_priority;
	int32_t		base_priority;
	int32_t		cur_priority;
	int32_t		depressed;
	int32_t		depress_priority;
};
CTASSERT(sizeof(struct d_policy_timeshare_info) == 20);	/* count 5 */

kern_return_t
thread_info(thread_act_t act, thread_flavor_t flavor, thread_info_t out,
    mach_msg_type_number_t *countp)
{
	struct d_thread_basic_info bi;
	struct d_thread_identifier_info ii;
	struct d_policy_timeshare_info ti;
	struct thread *td;
	struct rusage ru;
	struct proc *p;

	switch (flavor) {
	case D_THREAD_BASIC_INFO:
		if (*countp < D_COUNT(bi))
			return (KERN_INVALID_ARGUMENT);
		break;
	case D_THREAD_IDENTIFIER_INFO:
		if (*countp < D_COUNT(ii))
			return (KERN_INVALID_ARGUMENT);
		break;
	case D_THREAD_SCHED_TIMESHARE_INFO:
		if (*countp < D_COUNT(ti))
			return (KERN_INVALID_ARGUMENT);
		break;
	default:
		return (KERN_INVALID_ARGUMENT);
	}
	if ((td = mach_act_td(act)) == NULL)
		return (KERN_INVALID_ARGUMENT);
	p = td->td_proc;

	if (flavor == D_THREAD_SCHED_TIMESHARE_INFO) {
		/*
		 * xnu's default priority, plus the importance that
		 * thread_policy_set keeps: FreeBSD's priorities have another
		 * scale.  The H.264 decoder (AppleH264SW) asks this of each
		 * thread it makes, and crashes when it gets no answer.
		 */
		PROC_UNLOCK(p);
		memset(&ti, 0, sizeof(ti));
		mtx_lock(&mach_susp_mtx);
		ti.base_priority = D_BASEPRI_DEFAULT +
		    MAX(MIN(act->ith_policy[D_THREAD_PRECEDENCE_POLICY][0],
		    D_MAXPRI_USER - D_BASEPRI_DEFAULT), -D_BASEPRI_DEFAULT);
		mtx_unlock(&mach_susp_mtx);
		ti.max_priority = D_MAXPRI_USER;
		ti.cur_priority = ti.base_priority;
		ti.depress_priority = -1;
		memcpy(out, &ti, sizeof(ti));
		*countp = D_COUNT(ti);
		return (KERN_SUCCESS);
	}

	if (flavor == D_THREAD_IDENTIFIER_INFO) {
		/* xnu: thread_id, cthread_self (the TSD base), its queue */
		memset(&ii, 0, sizeof(ii));
		ii.thread_id = td->td_tid;
		ii.thread_handle = td->td_pcb->pcb_tpidrro_el0;
		_PHOLD(p);
		PROC_UNLOCK(p);
		if (mach_thread_dispatch_qaddr_hook != NULL &&
		    ii.thread_handle != 0)
			ii.dispatch_qaddr = mach_thread_dispatch_qaddr_hook(p,
			    ii.thread_handle);
		PRELE(p);
		memcpy(out, &ii, sizeof(ii));
		*countp = D_COUNT(ii);
		return (KERN_SUCCESS);
	}

	memset(&bi, 0, sizeof(bi));
	PROC_STATLOCK(p);
	thread_lock(td);
	rufetchtd(td, &ru);
	bi.cpu_usage = (int32_t)(((uint64_t)sched_pctcpu(td) *
	    D_TH_USAGE_SCALE) >> FSHIFT);
	if (TD_IS_RUNNING(td) || TD_ON_RUNQ(td) || TD_CAN_RUN(td))
		bi.run_state = D_TH_STATE_RUNNING;
	else if (TD_IS_SLEEPING(td) && (td->td_flags & TDF_SINTR) != 0)
		bi.run_state = D_TH_STATE_WAITING;
	else
		bi.run_state = D_TH_STATE_UNINTERRUPTIBLE;
	thread_unlock(td);
	PROC_STATUNLOCK(p);
	PROC_UNLOCK(p);
	bi.user_time[0] = ru.ru_utime.tv_sec;
	bi.user_time[1] = ru.ru_utime.tv_usec;
	bi.system_time[0] = ru.ru_stime.tv_sec;
	bi.system_time[1] = ru.ru_stime.tv_usec;
	bi.policy = D_POLICY_TIMESHARE;
	mtx_lock(&mach_susp_mtx);
	bi.suspend_count = act->ith_suspend;
	if (act->ith_suspend > 0)
		bi.run_state = D_TH_STATE_STOPPED;
	mtx_unlock(&mach_susp_mtx);
	memcpy(out, &bi, sizeof(bi));
	*countp = D_COUNT(bi);
	return (KERN_SUCCESS);
}

/*
 * ---- thread_policy_set / thread_policy_get (SDK mach/thread_policy.h) ----
 *
 * As xnu-7195 osfmk/kern/thread_policy.c, for the flavors a process can
 * set: the values are checked and kept, and get gives back what was set
 * or xnu's default (setting *get_default where xnu does). Nothing changes
 * FreeBSD's scheduling (my choice: a time constraint would mean realtime
 * priority, and a spinning realtime thread takes a CPU for good).
 * coreaudiod asks for THREAD_EXTENDED_POLICY in a loop until it gets it.
 */

#define	D_THREAD_EXTENDED_POLICY		1
#define	D_THREAD_TIME_CONSTRAINT_POLICY		2
#define	D_THREAD_AFFINITY_POLICY		4
#define	D_THREAD_BACKGROUND_POLICY		5
#define	D_THREAD_LATENCY_QOS_POLICY		7
#define	D_THREAD_THROUGHPUT_QOS_POLICY		8
#define	D_THREAD_QOS_POLICY			9
#define	D_THREAD_TIME_CONSTRAINT_WITH_PRIORITY_POLICY 10
#define	D_THREAD_QOS_LAST			7
#define	D_THREAD_QOS_MIN_TIER_IMPORTANCE	(-15)
#define	D_BASEPRI_RTQUEUES			97	/* BASEPRI_REALTIME + 1 */
#define	D_MAXPRI				127

/* Counts (integer_t) of each flavor's structure; 0: not settable here. */
static const mach_msg_type_number_t d_thread_policy_count[11] = {
	[D_THREAD_EXTENDED_POLICY] = 1,			/* timeshare */
	[D_THREAD_TIME_CONSTRAINT_POLICY] = 4,		/* period, computation,
							   constraint, preemptible */
	[D_THREAD_PRECEDENCE_POLICY] = 1,		/* importance */
	[D_THREAD_AFFINITY_POLICY] = 1,			/* affinity_tag */
	[D_THREAD_BACKGROUND_POLICY] = 1,		/* priority */
	[D_THREAD_LATENCY_QOS_POLICY] = 1,		/* latency tier */
	[D_THREAD_THROUGHPUT_QOS_POLICY] = 1,		/* throughput tier */
	[D_THREAD_QOS_POLICY] = 2,			/* qos_tier,
							   tier_importance */
	[D_THREAD_TIME_CONSTRAINT_WITH_PRIORITY_POLICY] = 5, /* and priority */
};

/*
 * xnu's sched_timebase_init values, in mach_absolute_time units (the
 * counter darwin.ko gives user space): the timeshare quantum's defaults
 * (std_quantum 10 ms; computation half of it) and the bounds of a
 * realtime computation (10 us to 50 ms).
 */
static uint32_t
d_abs_us(uint32_t us)
{

	return ((uint32_t)((uint64_t)MACH_ABSTIME_HZ * us / 1000000));
}

kern_return_t
thread_policy_set(thread_act_t act, int flavor, integer_t *info,
    mach_msg_type_number_t count)
{
	mach_msg_type_number_t need;

	if (act == THREAD_NULL || flavor < 1 || flavor > 10 ||
	    (need = d_thread_policy_count[flavor]) == 0)
		return (KERN_INVALID_ARGUMENT);
	switch (flavor) {
	case D_THREAD_EXTENDED_POLICY:
		/* a short count means timeshare, as xnu */
		break;
	case D_THREAD_TIME_CONSTRAINT_POLICY:
	case D_THREAD_TIME_CONSTRAINT_WITH_PRIORITY_POLICY:
		if (count < need)
			return (KERN_INVALID_ARGUMENT);
		if ((uint32_t)info[2] < (uint32_t)info[1] ||
		    (uint32_t)info[1] > d_abs_us(50000) ||
		    (uint32_t)info[1] < d_abs_us(10))
			return (KERN_INVALID_ARGUMENT);
		if (flavor == D_THREAD_TIME_CONSTRAINT_WITH_PRIORITY_POLICY &&
		    (info[4] < D_BASEPRI_RTQUEUES || info[4] > D_MAXPRI))
			return (KERN_INVALID_ARGUMENT);
		break;
	case D_THREAD_AFFINITY_POLICY:
		/* thread_affinity_is_supported() is false on arm64 */
		if (count < need)
			return (KERN_INVALID_ARGUMENT);
		return (KERN_NOT_SUPPORTED);
	case D_THREAD_QOS_POLICY:
		if (count < need || info[0] < 0 ||
		    info[0] >= D_THREAD_QOS_LAST || info[1] > 0 ||
		    info[1] < D_THREAD_QOS_MIN_TIER_IMPORTANCE)
			return (KERN_INVALID_ARGUMENT);
		break;
	default:
		if (count < need)
			return (KERN_INVALID_ARGUMENT);
		break;
	}

	mtx_lock(&mach_susp_mtx);
	memset(act->ith_policy[flavor], 0, sizeof(act->ith_policy[flavor]));
	if (flavor == D_THREAD_EXTENDED_POLICY)
		act->ith_policy[flavor][0] = count >= need ? info[0] : 1;
	else
		memcpy(act->ith_policy[flavor], info, need * sizeof(integer_t));
	act->ith_policy_set |= 1u << flavor;
	/* a time constraint makes it realtime; an extended policy undoes it */
	if (flavor == D_THREAD_TIME_CONSTRAINT_POLICY ||
	    flavor == D_THREAD_TIME_CONSTRAINT_WITH_PRIORITY_POLICY) {
		/* both flavors are read from flavor 2's slot, priority last */
		act->ith_policy_rt = 1;
		if (flavor == D_THREAD_TIME_CONSTRAINT_POLICY)
			act->ith_policy[flavor][4] = D_BASEPRI_RTQUEUES;
		else
			memcpy(act->ith_policy[D_THREAD_TIME_CONSTRAINT_POLICY],
			    act->ith_policy[flavor],
			    sizeof(act->ith_policy[flavor]));
	} else if (flavor == D_THREAD_EXTENDED_POLICY)
		act->ith_policy_rt = 0;
	mtx_unlock(&mach_susp_mtx);
	return (KERN_SUCCESS);
}

kern_return_t
thread_policy_get(thread_act_t act, int flavor, integer_t *info,
    mach_msg_type_number_t *countp, boolean_t *get_default)
{
	mach_msg_type_number_t need;
	int set, rt;

	if (act == THREAD_NULL || flavor < 1 || flavor > 10 ||
	    (need = d_thread_policy_count[flavor]) == 0)
		return (KERN_INVALID_ARGUMENT);
	/* xnu fills an extended policy only when there is room */
	if (flavor == D_THREAD_EXTENDED_POLICY && *countp < need)
		return (KERN_SUCCESS);
	if (*countp < need)
		return (KERN_INVALID_ARGUMENT);

	mtx_lock(&mach_susp_mtx);
	set = (act->ith_policy_set & (1u << flavor)) != 0;
	rt = act->ith_policy_rt;
	switch (flavor) {
	case D_THREAD_EXTENDED_POLICY:
		info[0] = 1;			/* timeshare */
		if (*get_default)
			break;
		if (rt)
			*get_default = TRUE;
		else if (set)
			info[0] = act->ith_policy[flavor][0];
		break;
	case D_THREAD_TIME_CONSTRAINT_POLICY:
	case D_THREAD_TIME_CONSTRAINT_WITH_PRIORITY_POLICY:
		if (!*get_default && !rt)
			*get_default = TRUE;
		if (*get_default) {
			info[0] = 0;
			info[1] = (integer_t)d_abs_us(5000);
			info[2] = (integer_t)d_abs_us(10000);
			info[3] = 1;		/* preemptible */
			if (need == 5)
				info[4] = D_BASEPRI_RTQUEUES;
		} else
			memcpy(info,
			    act->ith_policy[D_THREAD_TIME_CONSTRAINT_POLICY],
			    need * sizeof(integer_t));
		break;
	case D_THREAD_AFFINITY_POLICY:
		info[0] = 0;			/* THREAD_AFFINITY_TAG_NULL */
		break;
	default:
		/* precedence, background, latency, throughput, QoS: 0 */
		if (!*get_default && set)
			memcpy(info, act->ith_policy[flavor],
			    need * sizeof(integer_t));
		else
			memset(info, 0, need * sizeof(integer_t));
		break;
	}
	mtx_unlock(&mach_susp_mtx);
	*countp = need;
	return (KERN_SUCCESS);
}

/* ---- exception ports (the thread versions of ipc_tt.c's task ones) ---- */

static kern_return_t
mach_exc_check(exception_mask_t mask, ipc_port_t port,
    exception_behavior_t behavior)
{

	if (mask & ~EXC_MASK_VALID)
		return (KERN_INVALID_ARGUMENT);
	if (IP_VALID(port)) {
		switch (behavior & ~MACH_EXCEPTION_MASK) {
		case EXCEPTION_DEFAULT:
		case EXCEPTION_STATE:
		case EXCEPTION_STATE_IDENTITY:
			break;
		case EXCEPTION_IDENTITY_PROTECTED:
		case EXCEPTION_STATE_IDENTITY_PROTECTED:
			/*
			 * As task_set_exception_ports: with 64-bit codes only,
			 * and taken but not delivered yet
			 * (mach_exception_deliver fails it, and the next
			 * handler gets the exception).  SpotlightIndex sets
			 * the first on its threads and aborts if it can't
			 * (corespotlightd).
			 */
			if (behavior & MACH_EXCEPTION_CODES)
				break;
			/* FALLTHROUGH */
		default:
			return (KERN_INVALID_ARGUMENT);
		}
	}
	return (KERN_SUCCESS);
}

/*
 * Fill the masks/handlers/behaviors/flavors arrays from act's actions for
 * mask, one entry per distinct (port, behavior, flavor), as xnu does; at
 * most *countp entries. act locked.
 */
static void
mach_exc_collect(thread_act_t act, exception_mask_t mask,
    exception_mask_array_t masks, mach_msg_type_number_t *countp,
    exception_handler_array_t ports, exception_behavior_array_t behaviors,
    exception_flavor_array_t flavors)
{
	unsigned int i, j, count;

	count = 0;
	for (i = FIRST_EXCEPTION; i < EXC_TYPES_COUNT; i++) {
		if ((mask & (1 << i)) == 0)
			continue;
		for (j = 0; j < count; j++) {
			if ((ipc_port_t)ports[j] == act->exc_actions[i].port &&
			    behaviors[j] == act->exc_actions[i].behavior &&
			    flavors[j] == act->exc_actions[i].flavor) {
				masks[j] |= 1 << i;
				break;
			}
		}
		if (j < count)
			continue;
		if (count >= *countp)
			break;
		masks[count] = 1 << i;
		ports[count] = (exception_handler_t)
		    ipc_port_copy_send(act->exc_actions[i].port);
		behaviors[count] = act->exc_actions[i].behavior;
		flavors[count] = act->exc_actions[i].flavor;
		count++;
	}
	*countp = count;
}

/* Set the actions for mask; the old send rights go to old_port[]. */
static void
mach_exc_set(thread_act_t act, exception_mask_t mask, ipc_port_t port,
    exception_behavior_t behavior, thread_state_flavor_t flavor,
    ipc_port_t old_port[EXC_TYPES_COUNT])
{
	int i;

	for (i = FIRST_EXCEPTION; i < EXC_TYPES_COUNT; i++) {
		old_port[i] = IP_NULL;
		if ((mask & (1 << i)) == 0)
			continue;
		old_port[i] = act->exc_actions[i].port;
		act->exc_actions[i].port = ipc_port_copy_send(port);
		act->exc_actions[i].behavior = behavior;
		act->exc_actions[i].flavor = flavor;
	}
}

static void
mach_exc_release(ipc_port_t old_port[EXC_TYPES_COUNT], ipc_port_t port)
{
	int i;

	for (i = FIRST_EXCEPTION; i < EXC_TYPES_COUNT; i++)
		if (IP_VALID(old_port[i]))
			ipc_port_release_send(old_port[i]);
	if (IP_VALID(port))		/* consume the caller's send right */
		ipc_port_release_send(port);
}

kern_return_t
thread_set_exception_ports(thread_act_t act, exception_mask_t mask,
    mach_port_t new_port, exception_behavior_t behavior,
    thread_state_flavor_t flavor)
{
	ipc_port_t port = (ipc_port_t)new_port;
	ipc_port_t old_port[EXC_TYPES_COUNT];
	kern_return_t kr;

	if (act == THREAD_NULL)
		return (KERN_INVALID_ARGUMENT);
	if ((kr = mach_exc_check(mask, port, behavior)) != KERN_SUCCESS)
		return (kr);
	act_lock(act);
	if (act->ith_self == IP_NULL) {
		act_unlock(act);
		return (KERN_FAILURE);
	}
	mach_exc_set(act, mask, port, behavior, flavor, old_port);
	act_unlock(act);
	mach_exc_release(old_port, port);
	return (KERN_SUCCESS);
}

kern_return_t
thread_get_exception_ports(thread_act_t act, exception_mask_t mask,
    exception_mask_array_t masks, mach_msg_type_number_t *countp,
    exception_handler_array_t ports, exception_behavior_array_t behaviors,
    exception_flavor_array_t flavors)
{

	if (act == THREAD_NULL || (mask & ~EXC_MASK_VALID) != 0)
		return (KERN_INVALID_ARGUMENT);
	act_lock(act);
	if (act->ith_self == IP_NULL) {
		act_unlock(act);
		return (KERN_FAILURE);
	}
	mach_exc_collect(act, mask, masks, countp, ports, behaviors, flavors);
	act_unlock(act);
	return (KERN_SUCCESS);
}

kern_return_t
thread_swap_exception_ports(thread_act_t act, exception_mask_t mask,
    mach_port_t new_port, exception_behavior_t behavior,
    thread_state_flavor_t flavor, exception_mask_array_t masks,
    mach_msg_type_number_t *countp, exception_handler_array_t ports,
    exception_behavior_array_t behaviors, exception_flavor_array_t flavors)
{
	ipc_port_t port = (ipc_port_t)new_port;
	ipc_port_t old_port[EXC_TYPES_COUNT];
	kern_return_t kr;

	if (act == THREAD_NULL)
		return (KERN_INVALID_ARGUMENT);
	if ((kr = mach_exc_check(mask, port, behavior)) != KERN_SUCCESS)
		return (kr);
	act_lock(act);
	if (act->ith_self == IP_NULL) {
		act_unlock(act);
		return (KERN_FAILURE);
	}
	mach_exc_collect(act, mask, masks, countp, ports, behaviors, flavors);
	mach_exc_set(act, mask, port, behavior, flavor, old_port);
	act_unlock(act);
	mach_exc_release(old_port, port);
	return (KERN_SUCCESS);
}

/* ---- module ---- */

void
mach_thread_act_init(void)
{

	mtx_init(&mach_susp_mtx, "mach suspend", NULL, MTX_DEF);
	ast_register(TDA_MOD1, ASTR_ASTF_REQUIRED, 0, mach_susp_ast);
}

void
mach_thread_act_fini(void)
{

	ast_deregister(TDA_MOD1);
	mtx_destroy(&mach_susp_mtx);
}
