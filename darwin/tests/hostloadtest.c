/*
 * hostloadtest: what Activity Monitor and JavaScriptCore ask mach.ko for:
 * host_processor_info (each processor's load, and its basic information),
 * host_statistics' HOST_CPU_LOAD_INFO, and a suspended thread's registers
 * marked as not signed.  Build: sh semtest.sh hostloadtest.
 */
#include <mach/mach.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/sysctl.h>
#include <sys/ucontext.h>
#include <unistd.h>

#define	NO_PTRAUTH	0x1	/* __DARWIN_ARM_THREAD_STATE64_FLAGS_... */

static int passed, failed;
static volatile int spinning, done;
static volatile uint32_t sigflags;

static void
expect(int ok, const char *what)
{
	printf("%s: %s\n", ok ? "ok" : "FAIL", what);
	if (ok)
		passed++;
	else
		failed++;
}

static void *
spin(void *arg)
{

	spinning = 1;
	while (!done)
		;
	return (arg);
}

static void
on_signal(int sig, siginfo_t *si, void *uc)
{

	(void)sig;
	(void)si;
	/* (the word after cpsr, whatever the SDK calls it) */
	sigflags = (&((ucontext_t *)uc)->uc_mcontext->__ss.__cpsr)[1];
}

static int
load(natural_t *np, uint64_t sum[CPU_STATE_MAX])
{
	processor_info_array_t info;
	mach_msg_type_number_t cnt;
	natural_t i, n;
	int s;

	if (host_processor_info(mach_host_self(), PROCESSOR_CPU_LOAD_INFO, &n,
	    &info, &cnt) != KERN_SUCCESS || cnt != n * CPU_STATE_MAX)
		return (0);
	for (s = 0; s < CPU_STATE_MAX; s++)
		for (sum[s] = 0, i = 0; i < n; i++)
			sum[s] += (natural_t)info[i * CPU_STATE_MAX + s];
	*np = n;
	return (vm_deallocate(mach_task_self(), (vm_address_t)info,
	    cnt * sizeof(*info)) == KERN_SUCCESS);
}

int
main(void)
{
	struct sigaction sa = { .sa_sigaction = on_signal,
	    .sa_flags = SA_SIGINFO };
	uint64_t a[CPU_STATE_MAX], b[CPU_STATE_MAX], all, used;
	host_cpu_load_info_data_t cpu;
	mach_msg_type_number_t cnt;
	processor_info_array_t info;
	arm_thread_state64_t ts;
	thread_act_t act;
	natural_t n = 0, n2;
	pthread_t t;
	size_t len = sizeof(int);
	int ncpu = 0;

	(void)sysctlbyname("hw.ncpu", &ncpu, &len, NULL, 0);
	pthread_create(&t, NULL, spin, NULL);
	while (!spinning)
		usleep(1000);
	expect(load(&n, a), "host_processor_info(PROCESSOR_CPU_LOAD_INFO)");
	expect((int)n == ncpu, "an entry for each processor");
	sleep(2);
	expect(load(&n2, b) && n2 == n, "and again 2 seconds later");
	all = (b[0] + b[1] + b[2] + b[3]) - (a[0] + a[1] + a[2] + a[3]);
	used = b[CPU_STATE_USER] - a[CPU_STATE_USER];
	printf("    %llu ticks on %u processors, %llu of them user's\n",
	    (unsigned long long)all, n, (unsigned long long)used);
	expect(all > 200 * n * 8 / 10 && all < 200 * n * 13 / 10,
	    "the ticks are hundredths of a second");
	expect(used >= 150, "a busy thread's time is counted as user's");

	cnt = HOST_CPU_LOAD_INFO_COUNT;
	expect(host_statistics(mach_host_self(), HOST_CPU_LOAD_INFO,
	    (host_info_t)&cpu, &cnt) == KERN_SUCCESS &&
	    cnt == HOST_CPU_LOAD_INFO_COUNT, "host_statistics' CPU load");
	expect(cpu.cpu_ticks[CPU_STATE_IDLE] >= b[CPU_STATE_IDLE] - n &&
	    cpu.cpu_ticks[CPU_STATE_IDLE] < b[CPU_STATE_IDLE] + 100 * n,
	    "which is the processors' together");

	expect(host_processor_info(mach_host_self(), PROCESSOR_BASIC_INFO, &n2,
	    &info, &cnt) == KERN_SUCCESS && n2 == n &&
	    cnt == n * PROCESSOR_BASIC_INFO_COUNT, "PROCESSOR_BASIC_INFO");
	expect(host_processor_info(mach_host_self(), 99, &n2, &info, &cnt) ==
	    KERN_INVALID_ARGUMENT, "an unknown kind is refused");

	act = pthread_mach_thread_np(t);
	cnt = ARM_THREAD_STATE64_COUNT;
	expect(thread_suspend(act) == KERN_SUCCESS &&
	    thread_get_state(act, ARM_THREAD_STATE64, (thread_state_t)&ts,
	    &cnt) == KERN_SUCCESS, "a suspended thread's registers");
	expect((&ts.__cpsr)[1] == NO_PTRAUTH, "marked as not signed");
	expect(thread_set_state(act, ARM_THREAD_STATE64, (thread_state_t)&ts,
	    cnt) == KERN_SUCCESS && thread_resume(act) == KERN_SUCCESS,
	    "and set again");
	done = 1;
	expect(pthread_join(t, NULL) == 0, "it goes on with them");

	sigaction(SIGUSR1, &sa, NULL);
	raise(SIGUSR1);
	expect(sigflags == NO_PTRAUTH, "a signal handler's too");

	printf("%d passed, %d failed\n", passed, failed);
	return (failed != 0);
}
