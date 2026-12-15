/*
 * pactest-fbsd: a FreeBSD process keeps pointer authentication in
 * userspace (ptrauth_user_disable is for Darwin images only; every exec
 * turns it back on). Built and run by pactest.sh.
 */
#include <stdint.h>
#include <stdio.h>

int
main(void)
{
	register uint64_t x0 __asm__("x0") = 0x100004000;
	register uint64_t x1 __asm__("x1") = 0x1234;
	uint64_t p = x0;

	/* PACIA x0, x1 */
	__asm__ __volatile__(".inst 0xdac10020" : "+r"(x0) : "r"(x1));
	printf("%s FreeBSD: pointer authentication on (PACIA %#jx -> %#jx)\n",
	    x0 != p ? "ok  " : "FAIL", (uintmax_t)p, (uintmax_t)x0);
	return (x0 == p);
}
