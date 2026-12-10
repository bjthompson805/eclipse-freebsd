/*
 * Mach thread control under mach.ko's thread_act subsystem and task_threads:
 * thread_suspend/resume (spinning and self-suspended threads), thread_info
 * (BASIC, IDENTIFIER), thread_get/set_state (ARM_THREAD_STATE64 with a pc
 * redirect, the unified ARM_THREAD_STATE, ARM_NEON_STATE64 through d8,
 * ARM_EXCEPTION_STATE64, ARM_DEBUG_STATE64), a thread blocked in the
 * kernel, and thread exception ports.  Build: semtest.sh thractest.
 */
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <mach/mach.h>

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

static volatile uint64_t spin_count;
static volatile int spin_stop;
static volatile uint64_t landed;
static mach_port_t spin_port, self_port;
static volatile int self_after;
static volatile int neon_go;
static volatile double neon_out;
static int blockpipe[2];

static void *
spinner(void *arg)
{
	(void)arg;
	spin_port = mach_thread_self();
	while (!spin_stop)
		spin_count++;
	return (NULL);
}

/* Where thread_set_state sends the spinner: records x0, never returns. */
static void
landing(uint64_t x0)
{
	landed = x0;
	for (;;)
		pause();
}

static void *
self_suspender(void *arg)
{
	(void)arg;
	self_port = mach_thread_self();
	thread_suspend(self_port);
	self_after = 1;
	return (NULL);
}

static void *
neon_worker(void *arg)
{
	double out;

	(void)arg;
	__asm__ volatile(
	    "fmov	d8, #1.5\n"
	    "1:	ldr	w9, [%1]\n"
	    "	cbz	w9, 1b\n"
	    "	fmov	%d0, d8\n"
	    : "=w" (out) : "r" (&neon_go) : "x9", "d8", "memory");
	neon_out = out;
	return (NULL);
}

static void *
blocker(void *arg)
{
	char c;

	(void)arg;
	read(blockpipe[0], &c, 1);
	return (NULL);
}

int
main(void)
{
	thread_act_array_t list;
	mach_msg_type_number_t n, cnt, i;
	pthread_t sp, ss, nw, bl;
	arm_thread_state64_t ts;
	arm_unified_thread_state_t uts;
	arm_neon_state64_t ns;
	arm_exception_state64_t es;
	arm_debug_state64_t ds;
	thread_basic_info_data_t bi;
	thread_identifier_info_data_t ii;
	exception_mask_t masks[EXC_TYPES_COUNT];
	mach_port_t ports[EXC_TYPES_COUNT];
	exception_behavior_t behaviors[EXC_TYPES_COUNT];
	thread_state_flavor_t flavors[EXC_TYPES_COUNT];
	mach_port_t exc;
	kern_return_t kr;
	uint64_t c1, c2, tid, tsd;
	double d;
	int found;

	/* the pipe first: a blocker started before it would read fd 0 */
	pipe(blockpipe);
	pthread_create(&sp, NULL, spinner, NULL);
	pthread_create(&bl, NULL, blocker, NULL);
	while (spin_port == MACH_PORT_NULL || spin_count < 1000)
		usleep(1000);
	usleep(20000);

	/* task_threads */
	kr = task_threads(mach_task_self(), &list, &n);
	found = 0;
	for (i = 0; kr == KERN_SUCCESS && i < n; i++) {
		if (list[i] == spin_port)
			found = 1;
	}
	CHECK(kr == KERN_SUCCESS && n >= 3 && found,
	    "task_threads: kr %#x, %u threads, spinner listed %d", kr, n, found);
	for (i = 0; kr == KERN_SUCCESS && i < n; i++)
		mach_port_deallocate(mach_task_self(), list[i]);
	if (kr == KERN_SUCCESS)
		vm_deallocate(mach_task_self(), (vm_address_t)list,
		    n * sizeof(*list));

	/* suspend a spinning thread */
	kr = thread_suspend(spin_port);
	CHECK(kr == KERN_SUCCESS, "thread_suspend (kr %#x)", kr);
	usleep(30000);
	c1 = spin_count;
	usleep(100000);
	c2 = spin_count;
	CHECK(c1 == c2, "suspended thread stopped (%llu -> %llu)",
	    (unsigned long long)c1, (unsigned long long)c2);
	cnt = THREAD_BASIC_INFO_COUNT;
	kr = thread_info(spin_port, THREAD_BASIC_INFO, (thread_info_t)&bi,
	    &cnt);
	CHECK(kr == KERN_SUCCESS && bi.suspend_count == 1 &&
	    bi.run_state == TH_STATE_STOPPED && bi.policy == POLICY_TIMESHARE,
	    "thread_info BASIC: suspend %d run_state %d, user %d.%06d s",
	    bi.suspend_count, bi.run_state, bi.user_time.seconds,
	    bi.user_time.microseconds);
	cnt = ARM_THREAD_STATE64_COUNT;
	memset(&ts, 0, sizeof(ts));
	kr = thread_get_state(spin_port, ARM_THREAD_STATE64,
	    (thread_state_t)&ts, &cnt);
	CHECK(kr == KERN_SUCCESS && cnt == ARM_THREAD_STATE64_COUNT &&
	    ts.__pc >= (uint64_t)(uintptr_t)spinner &&
	    ts.__pc < (uint64_t)(uintptr_t)spinner + 256 && ts.__sp != 0 &&
	    (ts.__cpsr & 0x1f) == 0,
	    "ARM_THREAD_STATE64: pc %#llx (spinner %p) sp %#llx cpsr %#x",
	    (unsigned long long)ts.__pc, (void *)spinner,
	    (unsigned long long)ts.__sp, ts.__cpsr);
	cnt = ARM_UNIFIED_THREAD_STATE_COUNT;
	kr = thread_get_state(spin_port, ARM_THREAD_STATE,
	    (thread_state_t)&uts, &cnt);
	CHECK(kr == KERN_SUCCESS && uts.ash.flavor == ARM_THREAD_STATE64 &&
	    uts.ash.count == ARM_THREAD_STATE64_COUNT &&
	    uts.ts_64.__pc == ts.__pc, "unified ARM_THREAD_STATE");
	cnt = ARM_EXCEPTION_STATE64_COUNT;
	kr = thread_get_state(spin_port, ARM_EXCEPTION_STATE64,
	    (thread_state_t)&es, &cnt);
	CHECK(kr == KERN_SUCCESS && cnt == ARM_EXCEPTION_STATE64_COUNT,
	    "ARM_EXCEPTION_STATE64: far %#llx esr %#x",
	    (unsigned long long)es.__far, es.__esr);
	cnt = 2;
	kr = thread_get_state(spin_port, ARM_THREAD_STATE64,
	    (thread_state_t)&ts, &cnt);
	CHECK(kr == KERN_INVALID_ARGUMENT, "short count refused (kr %#x)", kr);

	/* redirect it: pc = landing, x0 = magic */
	cnt = ARM_THREAD_STATE64_COUNT;
	thread_get_state(spin_port, ARM_THREAD_STATE64, (thread_state_t)&ts,
	    &cnt);
	ts.__pc = (uint64_t)(uintptr_t)landing;
	ts.__x[0] = 0x5eed1234;
	ts.__sp &= ~15ULL;
	kr = thread_set_state(spin_port, ARM_THREAD_STATE64,
	    (thread_state_t)&ts, ARM_THREAD_STATE64_COUNT);
	CHECK(kr == KERN_SUCCESS, "thread_set_state pc/x0 (kr %#x)", kr);
	kr = thread_resume(spin_port);
	CHECK(kr == KERN_SUCCESS, "thread_resume (kr %#x)", kr);
	usleep(50000);
	CHECK(landed == 0x5eed1234, "resumed at the new pc with x0 %#llx",
	    (unsigned long long)landed);
	kr = thread_resume(spin_port);
	CHECK(kr == KERN_FAILURE, "resume when not suspended -> KERN_FAILURE "
	    "(kr %#x)", kr);

	/* a thread blocked in the kernel (read on a pipe) */
	usleep(20000);
	kr = task_threads(mach_task_self(), &list, &n);
	cnt = ARM_THREAD_STATE64_COUNT;
	found = 0;
	for (i = 0; kr == KERN_SUCCESS && i < n; i++) {
		if (list[i] == spin_port || list[i] == mach_thread_self())
			continue;
		if (thread_get_state(list[i], ARM_THREAD_STATE64,
		    (thread_state_t)&ts, &cnt) == KERN_SUCCESS)
			found++;
	}
	CHECK(found >= 1, "thread_get_state on a blocked thread (%d)", found);
	write(blockpipe[1], "x", 1);
	pthread_join(bl, NULL);

	/* NEON: d8 read and rewritten while suspended */
	pthread_create(&nw, NULL, neon_worker, NULL);
	usleep(50000);
	kr = task_threads(mach_task_self(), &list, &n);
	exc = MACH_PORT_NULL;
	for (i = 0; kr == KERN_SUCCESS && i < n; i++) {
		cnt = ARM_NEON_STATE64_COUNT;
		if (list[i] == spin_port || list[i] == mach_thread_self())
			continue;
		thread_suspend(list[i]);
		if (thread_get_state(list[i], ARM_NEON_STATE64,
		    (thread_state_t)&ns, &cnt) == KERN_SUCCESS) {
			memcpy(&d, &ns.__v[8], sizeof(d));
			if (d == 1.5) {
				exc = list[i];
				continue;	/* keep it suspended */
			}
		}
		thread_resume(list[i]);
	}
	CHECK(exc != MACH_PORT_NULL, "ARM_NEON_STATE64: d8 = 1.5 found");
	if (exc != MACH_PORT_NULL) {
		d = 2.5;
		memcpy(&ns.__v[8], &d, sizeof(d));
		kr = thread_set_state(exc, ARM_NEON_STATE64,
		    (thread_state_t)&ns, ARM_NEON_STATE64_COUNT);
		CHECK(kr == KERN_SUCCESS, "set ARM_NEON_STATE64 (kr %#x)", kr);
		neon_go = 1;
		thread_resume(exc);
	} else
		neon_go = 1;
	pthread_join(nw, NULL);
	CHECK(neon_out == 2.5, "worker sees d8 = %g", neon_out);

	/* debug state: none in use, none settable */
	cnt = ARM_DEBUG_STATE64_COUNT;
	memset(&ds, 0xff, sizeof(ds));
	kr = thread_get_state(mach_thread_self(), ARM_DEBUG_STATE64,
	    (thread_state_t)&ds, &cnt);
	CHECK(kr == KERN_SUCCESS && ds.__bcr[0] == 0 && ds.__wcr[0] == 0 &&
	    cnt == ARM_DEBUG_STATE64_COUNT, "ARM_DEBUG_STATE64 reads disabled");
	ds.__bcr[0] = 1;
	kr = thread_set_state(mach_thread_self(), ARM_DEBUG_STATE64,
	    (thread_state_t)&ds, ARM_DEBUG_STATE64_COUNT);
	CHECK(kr == KERN_INVALID_ARGUMENT, "enabling a breakpoint refused "
	    "(kr %#x)", kr);

	/* thread_info IDENTIFIER */
	cnt = THREAD_IDENTIFIER_INFO_COUNT;
	kr = thread_info(mach_thread_self(), THREAD_IDENTIFIER_INFO,
	    (thread_info_t)&ii, &cnt);
	pthread_threadid_np(NULL, &tid);
	__asm__ volatile("mrs %0, tpidrro_el0" : "=r" (tsd));
	CHECK(kr == KERN_SUCCESS && ii.thread_id == tid &&
	    ii.thread_handle == tsd && ii.dispatch_qaddr >= tsd &&
	    ii.dispatch_qaddr < tsd + 4096,
	    "IDENTIFIER: id %llu (pthread %llu) handle %#llx qaddr %#llx",
	    (unsigned long long)ii.thread_id, (unsigned long long)tid,
	    (unsigned long long)ii.thread_handle,
	    (unsigned long long)ii.dispatch_qaddr);

	/* a thread suspending itself */
	pthread_create(&ss, NULL, self_suspender, NULL);
	usleep(100000);
	CHECK(self_port != MACH_PORT_NULL && self_after == 0,
	    "self-suspended thread waits");
	kr = thread_resume(self_port);
	pthread_join(ss, NULL);
	CHECK(kr == KERN_SUCCESS && self_after == 1,
	    "resumed self-suspended thread ran on");

	/* thread exception ports */
	mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &exc);
	mach_port_insert_right(mach_task_self(), exc, exc,
	    MACH_MSG_TYPE_MAKE_SEND);
	kr = thread_set_exception_ports(mach_thread_self(),
	    EXC_MASK_BAD_ACCESS | EXC_MASK_BAD_INSTRUCTION, exc,
	    EXCEPTION_STATE_IDENTITY | MACH_EXCEPTION_CODES,
	    ARM_THREAD_STATE64);
	CHECK(kr == KERN_SUCCESS, "thread_set_exception_ports (kr %#x)", kr);
	cnt = EXC_TYPES_COUNT;
	kr = thread_get_exception_ports(mach_thread_self(), EXC_MASK_ALL,
	    masks, &cnt, ports, behaviors, flavors);
	found = -1;
	for (i = 0; kr == KERN_SUCCESS && i < cnt; i++)
		if (ports[i] == exc)
			found = (int)i;
	CHECK(kr == KERN_SUCCESS && found >= 0 &&
	    masks[found] == (EXC_MASK_BAD_ACCESS | EXC_MASK_BAD_INSTRUCTION) &&
	    behaviors[found] == (int)(EXCEPTION_STATE_IDENTITY |
	    MACH_EXCEPTION_CODES) && flavors[found] == ARM_THREAD_STATE64,
	    "thread_get_exception_ports: %u entries, ours mask %#x",
	    cnt, found >= 0 ? masks[found] : 0);
	for (i = 0; kr == KERN_SUCCESS && i < cnt; i++)
		if (MACH_PORT_VALID(ports[i]))
			mach_port_deallocate(mach_task_self(), ports[i]);
	cnt = EXC_TYPES_COUNT;
	kr = thread_swap_exception_ports(mach_thread_self(),
	    EXC_MASK_BAD_ACCESS, MACH_PORT_NULL, EXCEPTION_DEFAULT, 0,
	    masks, &cnt, ports, behaviors, flavors);
	CHECK(kr == KERN_SUCCESS && cnt == 1 && ports[0] == exc &&
	    masks[0] == EXC_MASK_BAD_ACCESS, "thread_swap_exception_ports "
	    "returns the old handler (%u)", cnt);
	if (kr == KERN_SUCCESS && cnt == 1)
		mach_port_deallocate(mach_task_self(), ports[0]);
	cnt = EXC_TYPES_COUNT;
	kr = thread_get_exception_ports(mach_thread_self(),
	    EXC_MASK_BAD_ACCESS, masks, &cnt, ports, behaviors, flavors);
	CHECK(kr == KERN_SUCCESS && cnt == 1 && ports[0] == MACH_PORT_NULL,
	    "BAD_ACCESS handler now null");

	printf("%d/%d checks passed\n", checks - fails, checks);
	fflush(stdout);
	_exit(fails != 0);
}
