/*
 * Do general registers survive WFET (and WFE) at EL0 on this core?
 * wait_regs (wfxt_regs_asm.S) fills x0-x16 and x19-x28 with 0x1000 + n,
 * waits with a short timeout, and stores them. T8142 secondaries lose
 * registers across WFI and WFIT (aurora-silicon/linux PR #160/#162); the
 * kernel's DELAY() uses WFET whenever hw.feat.feat_wfxt is on.
 * Build: cc -O1 -o wfxt_regs wfxt_regs.c wfxt_regs_asm.S
 * Usage: cpuset -l <cpu> ./wfxt_regs [wfet|wfe] [iterations] [timeout ticks]
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void wait_regs(uint64_t out[29], uint64_t deadline, int wfe);

int
main(int argc, char **argv)
{
	const char *mode = argc > 1 ? argv[1] : "wfet";
	long n = argc > 2 ? atol(argv[2]) : 200000;
	uint64_t out[29], bad = 0, first = 0;
	uint64_t ticks = argc > 3 ? strtoull(argv[3], NULL, 0) : 200;	/* 24 MHz */
	int wfe = strcmp(mode, "wfe") == 0;

	for (long i = 0; i < n; i++) {
		uint64_t now;

		__asm__ volatile("mrs %0, cntvct_el0" : "=r"(now));
		memset(out, 0, sizeof(out));
		wait_regs(out, now + ticks, wfe);
		for (int r = 0; r <= 28; r++) {
			if (r == 17 || r == 18)
				continue;
			if (out[r] != 0x1000u + r) {
				if (bad++ == 0)
					first = i;
				if (bad <= 3)
					printf("iteration %ld: x%d = %#jx\n", i, r,
					    (uintmax_t)out[r]);
				break;
			}
		}
	}
	printf("%s: %ld waits, %ju with a register lost (first at %ju)\n", mode,
	    n, (uintmax_t)bad, (uintmax_t)first);
	return (bad != 0);
}
