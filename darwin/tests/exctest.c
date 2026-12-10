/*
 * Mach exception delivery (mach.ko mach_exception.c, darwin.ko
 * darwin_trapsignal): a handler thread receives the exception messages on
 * raw mach_msg (layouts as the stubs generated from exc.defs and
 * mach_exc.defs), for EXCEPTION_DEFAULT, EXCEPTION_STATE and
 * EXCEPTION_STATE_IDENTITY, 64-bit and 32-bit codes; it fixes the thread
 * through thread_set_state or the reply's new state, or refuses, and then
 * the signal is xnu's (ux_exception, arm sendsig si_code). Also brk, a
 * thread-level handler before the task's, and no handler at all.
 * Build: semtest.sh exctest.
 */
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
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

#pragma pack(push, 4)
/* mach_exc 2405-2407 (64-bit codes) */
struct req_raise64 {
	mach_msg_header_t Head;
	mach_msg_body_t msgh_body;
	mach_msg_port_descriptor_t thread;
	mach_msg_port_descriptor_t task;
	NDR_record_t NDR;
	exception_type_t exception;
	mach_msg_type_number_t codeCnt;
	int64_t code[2];
};
struct req_state64 {
	mach_msg_header_t Head;
	NDR_record_t NDR;
	exception_type_t exception;
	mach_msg_type_number_t codeCnt;
	int64_t code[2];
	int flavor;
	mach_msg_type_number_t old_stateCnt;
	natural_t old_state[144];
};
struct req_ident64 {
	mach_msg_header_t Head;
	mach_msg_body_t msgh_body;
	mach_msg_port_descriptor_t thread;
	mach_msg_port_descriptor_t task;
	NDR_record_t NDR;
	exception_type_t exception;
	mach_msg_type_number_t codeCnt;
	int64_t code[2];
	int flavor;
	mach_msg_type_number_t old_stateCnt;
	natural_t old_state[144];
};
/* exc 2402 (32-bit codes) */
struct req_state32 {
	mach_msg_header_t Head;
	NDR_record_t NDR;
	exception_type_t exception;
	mach_msg_type_number_t codeCnt;
	int32_t code[2];
	int flavor;
	mach_msg_type_number_t old_stateCnt;
	natural_t old_state[144];
};
struct reply_rc {
	mach_msg_header_t Head;
	NDR_record_t NDR;
	kern_return_t RetCode;
};
struct reply_state {
	mach_msg_header_t Head;
	NDR_record_t NDR;
	kern_return_t RetCode;
	int flavor;
	mach_msg_type_number_t new_stateCnt;
	natural_t new_state[144];
};
#pragma pack(pop)

static mach_port_t exc_port;
static volatile int refuse;		/* reply KERN_FAILURE */
static volatile int got_id, got_exc;
static volatile int64_t got_code0, got_code1;

static void *
handler(void *arg)
{
	union {
		mach_msg_header_t h;
		struct req_raise64 r;
		struct req_state64 s;
		struct req_ident64 i;
		struct req_state32 s32;
		char buf[2048];
	} m;
	struct reply_state rp;
	arm_thread_state64_t ts;
	mach_msg_type_number_t cnt;
	mach_port_t th;
	kern_return_t rc;
	mach_msg_size_t size;

	(void)arg;
	for (;;) {
		memset(&m, 0, sizeof(m));
		if (mach_msg(&m.h, MACH_RCV_MSG, 0, sizeof(m), exc_port,
		    MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL) != MACH_MSG_SUCCESS)
			continue;
		got_id = m.h.msgh_id;
		memset(&rp, 0, sizeof(rp));
		rp.NDR = NDR_record;
		rc = refuse ? KERN_FAILURE : KERN_SUCCESS;
		size = sizeof(struct reply_rc);
		switch (m.h.msgh_id) {
		case 2405:	/* mach_exception_raise: fix via thread state */
			got_exc = m.r.exception;
			got_code0 = m.r.code[0];
			got_code1 = m.r.code[1];
			th = m.r.thread.name;
			if (!refuse) {
				cnt = ARM_THREAD_STATE64_COUNT;
				thread_get_state(th, ARM_THREAD_STATE64,
				    (thread_state_t)&ts, &cnt);
				ts.__pc += 4;
				thread_set_state(th, ARM_THREAD_STATE64,
				    (thread_state_t)&ts, cnt);
			}
			mach_port_deallocate(mach_task_self(), th);
			mach_port_deallocate(mach_task_self(), m.r.task.name);
			break;
		case 2406:	/* mach_exception_raise_state: new state back */
		case 2407:
		case 2402:
			if (m.h.msgh_id == 2406) {
				got_exc = m.s.exception;
				got_code0 = m.s.code[0];
				got_code1 = m.s.code[1];
				memcpy(&ts, m.s.old_state, sizeof(ts));
				rp.flavor = m.s.flavor;
			} else if (m.h.msgh_id == 2407) {
				got_exc = m.i.exception;
				got_code0 = m.i.code[0];
				got_code1 = m.i.code[1];
				memcpy(&ts, m.i.old_state, sizeof(ts));
				rp.flavor = m.i.flavor;
				mach_port_deallocate(mach_task_self(),
				    m.i.thread.name);
				mach_port_deallocate(mach_task_self(),
				    m.i.task.name);
			} else {
				got_exc = m.s32.exception;
				got_code0 = m.s32.code[0];
				got_code1 = m.s32.code[1];
				memcpy(&ts, m.s32.old_state, sizeof(ts));
				rp.flavor = m.s32.flavor;
			}
			ts.__pc += 4;
			ts.__x[0] = 0x1234;
			memcpy(rp.new_state, &ts, sizeof(ts));
			rp.new_stateCnt = ARM_THREAD_STATE64_COUNT;
			size = sizeof(rp) - sizeof(rp.new_state) +
			    rp.new_stateCnt * sizeof(natural_t);
			break;
		default:
			rc = MIG_BAD_ID;
			break;
		}
		rp.RetCode = rc;
		rp.Head.msgh_bits =
		    MACH_MSGH_BITS(MACH_MSGH_BITS_REMOTE(m.h.msgh_bits), 0);
		rp.Head.msgh_remote_port = m.h.msgh_remote_port;
		rp.Head.msgh_local_port = MACH_PORT_NULL;
		rp.Head.msgh_id = m.h.msgh_id + 100;
		rp.Head.msgh_size = size;
		mach_msg(&rp.Head, MACH_SEND_MSG, size, 0, MACH_PORT_NULL,
		    MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
	}
	return (NULL);
}

/* x0 = 0x77, then the faulting instruction; returns x0 */
static uint64_t
load_at(uint64_t addr)
{
	register uint64_t x0 __asm__("x0") = 0x77;

	__asm__ volatile("ldr x0, [%1]" : "+r" (x0) : "r" (addr) : "memory");
	return (x0);
}

static uint64_t
store_at(uint64_t addr)
{
	register uint64_t x0 __asm__("x0") = 0x77;

	__asm__ volatile("str x0, [%1]" : "+r" (x0) : "r" (addr) : "memory");
	return (x0);
}

static uint64_t
brk_here(void)
{
	register uint64_t x0 __asm__("x0") = 0x77;

	__asm__ volatile("brk #0x7" : "+r" (x0) : : "memory");
	return (x0);
}

static sigjmp_buf jb;
static volatile int sig_no, sig_code;
static volatile uint64_t sig_addr;

static void
on_sig(int sig, siginfo_t *si, void *uc)
{
	(void)uc;
	sig_no = sig;
	sig_code = si->si_code;
	sig_addr = (uint64_t)(uintptr_t)si->si_addr;
	siglongjmp(jb, 1);
}

static void
set_task(int behavior)
{
	kern_return_t kr;

	kr = task_set_exception_ports(mach_task_self(),
	    EXC_MASK_BAD_ACCESS | EXC_MASK_BREAKPOINT, exc_port, behavior,
	    ARM_THREAD_STATE64);
	if (kr != KERN_SUCCESS)
		printf("task_set_exception_ports: %#x\n", kr);
}

int
main(void)
{
	struct sigaction sa;
	pthread_t ht;
	uint64_t v;
	char *ro;

	mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
	    &exc_port);
	mach_port_insert_right(mach_task_self(), exc_port, exc_port,
	    MACH_MSG_TYPE_MAKE_SEND);
	pthread_create(&ht, NULL, handler, NULL);
	ro = mmap(NULL, 16384, PROT_READ, MAP_ANON | MAP_PRIVATE, -1, 0);

	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = on_sig;
	sa.sa_flags = SA_SIGINFO;
	sigaction(SIGSEGV, &sa, NULL);
	sigaction(SIGBUS, &sa, NULL);
	sigaction(SIGTRAP, &sa, NULL);

	/* EXCEPTION_DEFAULT | MACH_EXCEPTION_CODES, fixed by set_state */
	set_task(EXCEPTION_DEFAULT | MACH_EXCEPTION_CODES);
	got_id = 0;
	v = load_at(0x10);
	CHECK(got_id == 2405 && got_exc == EXC_BAD_ACCESS &&
	    got_code0 == KERN_INVALID_ADDRESS && got_code1 == 0x10 && v == 0x77,
	    "DEFAULT: id %d exc %d code %#llx/%#llx, resumed past the load",
	    got_id, got_exc, (long long)got_code0, (long long)got_code1);

	/* EXCEPTION_STATE_IDENTITY: new state in the reply (x0, pc) */
	set_task(EXCEPTION_STATE_IDENTITY | MACH_EXCEPTION_CODES);
	got_id = 0;
	v = store_at((uint64_t)(uintptr_t)ro);
	CHECK(got_id == 2407 && got_exc == EXC_BAD_ACCESS &&
	    got_code0 == KERN_PROTECTION_FAILURE &&
	    got_code1 == (int64_t)(uintptr_t)ro && v == 0x1234,
	    "STATE_IDENTITY: id %d code %#llx, x0 from the reply %#llx",
	    got_id, (long long)got_code0, (unsigned long long)v);

	/* EXCEPTION_STATE | MACH_EXCEPTION_CODES */
	set_task(EXCEPTION_STATE | MACH_EXCEPTION_CODES);
	got_id = 0;
	v = load_at(0x20);
	CHECK(got_id == 2406 && got_code1 == 0x20 && v == 0x1234,
	    "STATE: id %d, x0 %#llx", got_id, (unsigned long long)v);

	/* EXCEPTION_STATE, 32-bit codes (exc 2402) */
	set_task(EXCEPTION_STATE);
	got_id = 0;
	v = load_at(0x30);
	CHECK(got_id == 2402 && got_code0 == KERN_INVALID_ADDRESS &&
	    got_code1 == 0x30 && v == 0x1234, "STATE 32-bit codes: id %d", got_id);

	/* brk: EXC_BREAKPOINT, code EXC_ARM_BREAKPOINT, subcode the pc */
	set_task(EXCEPTION_STATE_IDENTITY | MACH_EXCEPTION_CODES);
	got_id = 0;
	v = brk_here();
	CHECK(got_id == 2407 && got_exc == EXC_BREAKPOINT &&
	    got_code0 == EXC_ARM_BREAKPOINT && got_code1 != 0 && v == 0x1234,
	    "brk: exc %d code %lld pc %#llx", got_exc, (long long)got_code0,
	    (long long)got_code1);

	/* a thread handler comes before the task's */
	task_set_exception_ports(mach_task_self(), EXC_MASK_BAD_ACCESS,
	    MACH_PORT_NULL, EXCEPTION_DEFAULT, 0);
	thread_set_exception_ports(mach_thread_self(), EXC_MASK_BAD_ACCESS,
	    exc_port, EXCEPTION_DEFAULT | MACH_EXCEPTION_CODES,
	    ARM_THREAD_STATE64);
	got_id = 0;
	v = load_at(0x40);
	CHECK(got_id == 2405 && got_code1 == 0x40, "thread-level handler");
	thread_set_exception_ports(mach_thread_self(), EXC_MASK_BAD_ACCESS,
	    MACH_PORT_NULL, EXCEPTION_DEFAULT, 0);

	/* a handler that refuses: the signal, as xnu picks it */
	set_task(EXCEPTION_DEFAULT | MACH_EXCEPTION_CODES);
	refuse = 1;
	got_id = 0;
	sig_no = 0;
	if (sigsetjmp(jb, 1) == 0)
		(void)load_at(0x50);
	CHECK(got_id == 2405 && sig_no == SIGSEGV && sig_code == SEGV_ACCERR &&
	    sig_addr == 0x50, "refused: SIGSEGV si_code %d (xnu SEGV_ACCERR) "
	    "addr %#llx", sig_code, (unsigned long long)sig_addr);
	refuse = 0;

	/* no handler at all */
	task_set_exception_ports(mach_task_self(), EXC_MASK_ALL,
	    MACH_PORT_NULL, EXCEPTION_DEFAULT, 0);
	sig_no = 0;
	if (sigsetjmp(jb, 1) == 0)
		(void)store_at((uint64_t)(uintptr_t)ro);
	CHECK(sig_no == SIGBUS && sig_code == BUS_ADRALN &&
	    sig_addr == (uint64_t)(uintptr_t)ro,
	    "write to read-only memory: SIGBUS (xnu), si_code %d", sig_code);
	sig_no = 0;
	if (sigsetjmp(jb, 1) == 0)
		(void)load_at(0x60);
	CHECK(sig_no == SIGSEGV, "NULL page read: SIGSEGV");
	sig_no = 0;
	if (sigsetjmp(jb, 1) == 0)
		(void)brk_here();
	CHECK(sig_no == SIGTRAP, "brk without a handler: SIGTRAP");

	printf("%d/%d checks passed\n", checks - fails, checks);
	fflush(stdout);
	_exit(fails != 0);
}
