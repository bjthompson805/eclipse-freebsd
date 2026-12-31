/*
 * stackprobe PID [TID]: the return addresses on each thread's stack (or
 * TID's) of a running arm64 Darwin process, by its frame pointers, one
 * thread a line: "TID: PC LR ADDR...", for dladdrprobe to name (its BASE
 * is the lowest mapping of dyld_shared_cache_arm64e in procstat -v PID).
 * For a process that hangs: Apple's sample can't look at one in our jail.
 *
 * A FreeBSD program: cc -o stackprobe stackprobe.c; run as root, outside
 * the jail.  The process is stopped for the milliseconds it takes.
 */
#include <sys/types.h>
#include <sys/ptrace.h>
#include <sys/wait.h>
#include <machine/reg.h>

#include <err.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

/* without the pointer authentication bits */
#define	STRIP(p)	((uint64_t)(p) & 0x00007fffffffffffUL)
#define	FRAMES		64

int
main(int argc, char **argv)
{
	lwpid_t tids[512];
	struct reg r;
	pid_t pid;
	int i, k, n, only, status;

	if (argc < 2)
		errx(2, "usage: stackprobe PID [TID]");
	pid = atoi(argv[1]);
	only = argc > 2 ? atoi(argv[2]) : 0;
	if (ptrace(PT_ATTACH, pid, NULL, 0) != 0)
		err(1, "attach");
	if (waitpid(pid, &status, 0) != pid || !WIFSTOPPED(status))
		errx(1, "the process didn't stop");
	n = ptrace(PT_GETLWPLIST, pid, (caddr_t)tids, 512);
	if (n < 0)
		warn("threads");
	for (i = 0; i < n; i++) {
		uint64_t fp, last = 0, frame[2];

		if ((only != 0 && tids[i] != only) ||
		    ptrace(PT_GETREGS, tids[i], (caddr_t)&r, 0) != 0)
			continue;
		printf("%d: %#lx %#lx", tids[i], (unsigned long)r.elr,
		    (unsigned long)STRIP(r.lr));
		fp = r.x[29];
		for (k = 0; k < FRAMES && fp > last && (fp & 7) == 0; k++) {
			struct ptrace_io_desc io = {
				.piod_op = PIOD_READ_D,
				.piod_offs = (void *)(uintptr_t)fp,
				.piod_addr = frame,
				.piod_len = sizeof(frame),
			};

			if (ptrace(PT_IO, pid, (caddr_t)&io, 0) != 0 ||
			    io.piod_len != sizeof(frame) || frame[1] == 0)
				break;
			printf(" %#lx", (unsigned long)STRIP(frame[1]));
			last = fp;
			fp = frame[0];
		}
		printf("\n");
	}
	if (ptrace(PT_DETACH, pid, (caddr_t)1, 0) != 0)
		err(1, "detach");
	return (0);
}
