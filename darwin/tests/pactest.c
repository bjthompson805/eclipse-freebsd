/*
 * pactest: pointer authentication in userspace as xnu sets it. A process
 * whose executable is arm64e has it on; a plain arm64 one has it off (xnu's
 * disabled user JOP; darwin.ko: ptrauth_user_disable), so that the arm64e
 * system libraries it uses accept its unsigned pointers. PACIA, outside
 * the hint space, leaves the pointer as it is when the A instruction key is
 * off and puts a signature in its top bits when it is on.
 *
 * pactest.sh builds it twice: pactest (arm64, expects off) and pactest-e
 * (arm64e, expects on); either is told which by its name.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <dispatch/dispatch.h>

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
} while (0)

static uint64_t
pacia(uint64_t p, uint64_t modifier)
{
	register uint64_t x0 __asm__("x0") = p;
	register uint64_t x1 __asm__("x1") = modifier;

	/* PACIA x0, x1 */
	__asm__ __volatile__(".inst 0xdac10020" : "+r"(x0) : "r"(x1));
	return (x0);
}

int
main(int argc, char **argv)
{
	const char *name = strrchr(argv[0], '/');
	int arm64e = strcmp(name != NULL ? name + 1 : argv[0], "pactest-e") == 0;
	uint64_t p = 0x100004000, s;
	__block int ran = 0;

	(void)argc;
	setvbuf(stdout, NULL, _IONBF, 0);
	s = pacia(p, 0x1234);
	if (arm64e)
		CHECK(s != p, "arm64e: pointer authentication on (PACIA %#llx -> "
		    "%#llx)", (unsigned long long)p, (unsigned long long)s);
	else
		CHECK(s == p, "arm64: pointer authentication off (PACIA %#llx -> "
		    "%#llx)", (unsigned long long)p, (unsigned long long)s);

	/*
	 * A copied block, through libdispatch: in the Apple root, an arm64
	 * process's block went to _Block_copy, which authenticated its
	 * unsigned pointers and died with SIGILL (FEAT_FPAC). Not in
	 * pactest-e: upstream clang doesn't sign blocks as Apple's arm64e
	 * ABI does, so its blocks fail there however the kernel is set.
	 */
	if (arm64e)
		goto out;
	dispatch_sync(dispatch_get_global_queue(0, 0), ^{ ran = 1; });
	{
		dispatch_group_t g = dispatch_group_create();

		dispatch_group_async(g, dispatch_get_global_queue(0, 0),
		    ^{ ran++; });
		dispatch_group_wait(g, DISPATCH_TIME_FOREVER);
	}
	CHECK(ran == 2, "blocks through libdispatch ran (%d)", ran);
out:
	printf("%d/%d checks passed\n", checks - fails, checks);
	return (fails != 0);
}
