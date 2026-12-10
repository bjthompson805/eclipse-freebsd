/*
 * Darwin signal delivery under darwin.ko: SA_SIGINFO, the handler's mask,
 * state across a handler, sigaltstack, a fault handler leaving with
 * siglongjmp.  Build: semtest.sh sigtest.
 */
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>

static int fails, checks;

#define CHECK(cond, ...) do {						\
	checks++;							\
	if (cond)							\
		printf("ok   ");					\
	else {								\
		printf("FAIL ");					\
		fails++;						\
	}								\
	printf(__VA_ARGS__);						\
	printf("\n");							\
	fflush(stdout);							\
} while (0)

static volatile int h_sig, h_code, h_pid, h_blocked, h_count;
static volatile uintptr_t h_stack;
static volatile double h_clobber;

static void
info_handler(int sig, siginfo_t *si, void *uc)
{
	sigset_t cur;

	h_sig = si->si_signo;
	h_code = si->si_code;
	h_pid = si->si_pid;
	sigprocmask(SIG_BLOCK, NULL, &cur);
	h_blocked = sigismember(&cur, sig);
	h_stack = (uintptr_t)&cur;
	h_count++;
	/* clobber FP registers the interrupted code may be using */
	h_clobber = h_clobber * 3.0 + 1.0;
}

static sigjmp_buf jb;
static volatile void *fault_addr;

static void
segv_handler(int sig, siginfo_t *si, void *uc)
{
	fault_addr = si->si_addr;
	siglongjmp(jb, 1);
}

int
main(void)
{
	struct sigaction sa;
	sigset_t cur;
	stack_t ss;
	double a = 1.5, b = 2.25, r;
	char *page;
	static char altstack[65536];

	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = info_handler;
	sa.sa_flags = SA_SIGINFO;
	sigemptyset(&sa.sa_mask);
	CHECK(sigaction(SIGUSR2, &sa, NULL) == 0, "sigaction SA_SIGINFO");

	r = a * b;
	kill(getpid(), SIGUSR2);
	r += a * b;
	CHECK(h_count == 1 && h_sig == SIGUSR2,
	    "handler ran, si_signo %d", h_sig);
	CHECK(h_code == SI_USER && h_pid == getpid(),
	    "si_code %#x (SI_USER), si_pid %d", h_code, h_pid);
	CHECK(h_blocked, "signal blocked inside its handler");
	sigprocmask(SIG_BLOCK, NULL, &cur);
	CHECK(!sigismember(&cur, SIGUSR2), "mask restored after return");
	CHECK(r == 2 * 1.5 * 2.25, "FP state survived the handler (%g)", r);

	ss.ss_sp = altstack;
	ss.ss_size = sizeof(altstack);
	ss.ss_flags = 0;
	CHECK(sigaltstack(&ss, NULL) == 0, "sigaltstack");
	sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
	sigaction(SIGUSR2, &sa, NULL);
	kill(getpid(), SIGUSR2);
	CHECK(h_count == 2 && h_stack >= (uintptr_t)altstack &&
	    h_stack < (uintptr_t)altstack + sizeof(altstack),
	    "SA_ONSTACK handler ran on the alternate stack");

	page = mmap(NULL, 16384, PROT_NONE, MAP_ANON | MAP_PRIVATE, -1, 0);
	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = segv_handler;
	sa.sa_flags = SA_SIGINFO;
	sigaction(SIGSEGV, &sa, NULL);
	sigaction(SIGBUS, &sa, NULL);
	if (sigsetjmp(jb, 1) == 0) {
		page[100] = 1;
		CHECK(0, "store to a PROT_NONE page didn't fault");
	} else
		CHECK(fault_addr == page + 100,
		    "SIGSEGV handler, si_addr %p, left by siglongjmp",
		    fault_addr);
	sigprocmask(SIG_BLOCK, NULL, &cur);
	CHECK(!sigismember(&cur, SIGSEGV), "siglongjmp restored the mask");

	printf("%d of %d checks passed\n", checks - fails, checks);
	return (fails != 0);
}
