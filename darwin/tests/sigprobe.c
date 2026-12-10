/* Prints Darwin arm64 signal-frame layouts as the SDK headers define them. */
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <sys/ucontext.h>
#include <mach/arm/thread_status.h>

#define P(t, m) printf("%-40s off %3zu size %zu\n", #t "." #m, offsetof(t, m), sizeof(((t *)0)->m))

int
main(void)
{
	printf("siginfo_t %zu, ucontext_t %zu, mcontext64 %zu, stack_t %zu\n",
	    sizeof(siginfo_t), sizeof(ucontext_t),
	    sizeof(struct __darwin_mcontext64), sizeof(stack_t));
	P(siginfo_t, si_signo); P(siginfo_t, si_errno); P(siginfo_t, si_code);
	P(siginfo_t, si_pid); P(siginfo_t, si_uid); P(siginfo_t, si_status);
	P(siginfo_t, si_addr); P(siginfo_t, si_value); P(siginfo_t, si_band);
	P(siginfo_t, __pad);
	P(ucontext_t, uc_onstack); P(ucontext_t, uc_sigmask);
	P(ucontext_t, uc_stack); P(ucontext_t, uc_link);
	P(ucontext_t, uc_mcsize); P(ucontext_t, uc_mcontext);
	P(stack_t, ss_sp); P(stack_t, ss_size); P(stack_t, ss_flags);
	P(struct __darwin_mcontext64, __es); P(struct __darwin_mcontext64, __ss);
	P(struct __darwin_mcontext64, __ns);
	P(struct __darwin_arm_exception_state64, __far);
	P(struct __darwin_arm_exception_state64, __esr);
	P(struct __darwin_arm_exception_state64, __exception);
	P(struct __darwin_arm_thread_state64, __x);
	P(struct __darwin_arm_thread_state64, __fp);
	P(struct __darwin_arm_thread_state64, __lr);
	P(struct __darwin_arm_thread_state64, __sp);
	P(struct __darwin_arm_thread_state64, __pc);
	P(struct __darwin_arm_thread_state64, __cpsr);
	P(struct __darwin_arm_neon_state64, __v);
	P(struct __darwin_arm_neon_state64, __fpsr);
	P(struct __darwin_arm_neon_state64, __fpcr);
	printf("SS_ONSTACK %d SS_DISABLE %d SA_ONSTACK %d SA_SIGINFO %d SA_RESETHAND %d SA_NODEFER %d SA_RESTART %d\n",
	    SS_ONSTACK, SS_DISABLE, SA_ONSTACK, SA_SIGINFO, SA_RESETHAND, SA_NODEFER, SA_RESTART);
	printf("ARM_THREAD_STATE64_COUNT %d EXC %d NEON %d\n", ARM_THREAD_STATE64_COUNT,
	    ARM_EXCEPTION_STATE64_COUNT, ARM_NEON_STATE64_COUNT);
	printf("SEGV_MAPERR %d SEGV_ACCERR %d BUS_ADRALN %d ILL_ILLTRP %d SI_USER %d SI_QUEUE %d\n",
	    SEGV_MAPERR, SEGV_ACCERR, BUS_ADRALN, ILL_ILLTRP, SI_USER, SI_QUEUE);
	return (0);
}
