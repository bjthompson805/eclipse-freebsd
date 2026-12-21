/*
 * sysmprobe: sysmond's process checks, which it asserts and traps on.
 * For every pid proc_listpids(PROC_ALL_PIDS) gives:
 *  - proc_pidinfo(pid, PROC_PIDT_BSDINFOWITHUNIQID (18), 0, buf, 192): when
 *    it answers 192 bytes, pbi_pid (offset 12) must be pid;
 *  - proc_pidinfo(pid, PROC_PIDCOALITIONINFO (20), 1, buf, 40): the
 *    resource coalition id (1 when the call fails); the smallest of them
 *    must be 1.
 * Prints each pid that breaks one, and the totals.
 * Build: sh semtest.sh sysmprobe; run in the Apple jail as root.
 */
#include <libproc.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int
main(void)
{
	int n, i, r, bad_pid = 0, small = 0;
	uint64_t min = UINT64_MAX;
	int *pids;

	n = proc_listpids(PROC_ALL_PIDS, 0, NULL, 0);
	printf("size query: %d\n", n);
	pids = calloc(1, n + 64 * sizeof(int));
	n = proc_listpids(PROC_ALL_PIDS, 0, pids, n + 64 * sizeof(int)) /
	    (int)sizeof(int);
	printf("%d pids\n", n);
	for (i = 0; i < n; i++) {
		uint8_t b[192];
		uint64_t c[5];
		uint32_t got;
		uint64_t id;

		memset(b, 0, sizeof(b));
		r = proc_pidinfo(pids[i], 18, 0, b, sizeof(b));
		memcpy(&got, b + 12, 4);
		if (r == (int)sizeof(b) && got != (uint32_t)pids[i]) {
			printf("pid %d: pbi_pid %u\n", pids[i], got);
			bad_pid++;
		}
		memset(c, 0, sizeof(c));
		r = proc_pidinfo(pids[i], 20, 1, c, 40);
		id = r == 40 ? c[0] : 1;
		if (id < min)
			min = id;
		if (id < 1) {
			printf("pid %d (%s): coalition ids %llu %llu (r %d)\n",
			    pids[i], (char *)b + 64, (unsigned long long)c[0],
			    (unsigned long long)c[1], r);
			small++;
		}
	}
	printf("pbi_pid mismatches %d; smallest coalition id %llu (%d below 1)\n",
	    bad_pid, (unsigned long long)min, small);
	return (bad_pid != 0 || min != 1);
}
