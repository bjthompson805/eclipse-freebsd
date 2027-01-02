/*
 * gpuqueueprobe PID: the notification queues darwin.ko shares with a Metal
 * program (IOGPU's, one for each command queue): for each its size, head
 * (moved by the program) and tail (moved by darwin.ko).  Head behind tail
 * while the program waits for its GPU work: it wasn't woken.
 *
 * The queues are found by their header: u32 size (of entries of 40 + 4
 * bytes), head, tail, in a mapping of just that size.
 *
 * A FreeBSD program: cc -o gpuqueueprobe gpuqueueprobe.c -lutil; run as
 * root, outside the jail.  The process is stopped while it is read.
 */
#include <sys/types.h>
#include <sys/param.h>
#include <sys/ptrace.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#include <sys/wait.h>

#include <err.h>
#include <libutil.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define	ENTRY	44

int
main(int argc, char **argv)
{
	struct kinfo_vmentry *v;
	pid_t pid;
	int i, n, status, seen = 0, behind = 0;

	if (argc < 2)
		errx(2, "usage: gpuqueueprobe PID");
	pid = atoi(argv[1]);
	if ((v = kinfo_getvmmap(pid, &n)) == NULL)
		err(1, "mappings");
	if (ptrace(PT_ATTACH, pid, NULL, 0) != 0)
		err(1, "attach");
	if (waitpid(pid, &status, 0) != pid || !WIFSTOPPED(status))
		errx(1, "the process didn't stop");
	for (i = 0; i < n; i++) {
		const uint64_t size = v[i].kve_end - v[i].kve_start;
		uint32_t h[3];
		struct ptrace_io_desc io = {
			.piod_op = PIOD_READ_D,
			.piod_offs = (void *)(uintptr_t)v[i].kve_start,
			.piod_addr = h,
			.piod_len = sizeof(h),
		};

		if (v[i].kve_type != KVME_TYPE_PHYS || size > 1024 * 1024 ||
		    ptrace(PT_IO, pid, (caddr_t)&io, 0) != 0 ||
		    io.piod_len != sizeof(h))
			continue;
		if (h[0] == 0 || h[0] % ENTRY != 0 || h[0] >= size ||
		    size - h[0] > 2 * PAGE_SIZE || h[1] > h[0] || h[2] > h[0])
			continue;
		seen++;
		if (h[1] != h[2]) {
			behind++;
			printf("%#jx: size %u, head %u, tail %u: NOT READ\n",
			    (uintmax_t)v[i].kve_start, h[0], h[1], h[2]);
		}
	}
	if (ptrace(PT_DETACH, pid, (caddr_t)1, 0) != 0)
		err(1, "detach");
	printf("%d queues, %d with something not read\n", seen, behind);
	return (0);
}
