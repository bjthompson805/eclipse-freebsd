/*
 * memprobe PID find VALUE [MASK]: the addresses in a process's private
 * writable memory of 8-byte words with (word & MASK) == VALUE (an object's
 * isa: MASK 0x7ffffffffff8);
 * memprobe PID find4 A B: of a 4-byte A with a B after it (an integer size);
 * memprobe PID read ADDR LEN: its memory, as 8-byte words.
 *
 * For looking at what an Apple process keeps, when its code alone doesn't
 * say.  A FreeBSD program: cc -o memprobe memprobe.c -lutil; run as root,
 * outside the jail.  The process is stopped while it is read, and not
 * changed.
 */
#include <sys/types.h>
#include <sys/ptrace.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#include <sys/wait.h>

#include <err.h>
#include <libutil.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define	CHUNK	(1024 * 1024)

static pid_t pid;

static size_t
get(uint64_t addr, void *buf, size_t len)
{
	struct ptrace_io_desc io = {
		.piod_op = PIOD_READ_D,
		.piod_offs = (void *)(uintptr_t)addr,
		.piod_addr = buf,
		.piod_len = len,
	};

	return (ptrace(PT_IO, pid, (caddr_t)&io, 0) != 0 ? 0 : io.piod_len);
}

int
main(int argc, char **argv)
{
	static uint64_t buf[CHUNK / 8];
	struct kinfo_vmentry *vm;
	uint64_t a, v, mask = ~0UL, at, len;
	size_t n, i;
	int cnt, k, status, four;

	if (argc < 4)
		errx(2, "usage: memprobe PID find VALUE [MASK] | find4 A B | "
		    "read ADDR LEN");
	pid = atoi(argv[1]);
	v = strtoull(argv[3], NULL, 0);
	if (argc > 4)
		mask = strtoull(argv[4], NULL, 0);
	four = strcmp(argv[2], "find4") == 0;
	if ((vm = kinfo_getvmmap(pid, &cnt)) == NULL)
		err(1, "kinfo_getvmmap");
	if (ptrace(PT_ATTACH, pid, NULL, 0) != 0)
		err(1, "attach");
	if (waitpid(pid, &status, 0) != pid || !WIFSTOPPED(status))
		errx(1, "the process didn't stop");
	if (strcmp(argv[2], "read") == 0) {
		len = mask < CHUNK ? mask : CHUNK;
		n = get(v, buf, len);
		for (i = 0; i < n / 8; i++)
			printf("%s%016lx%s", i % 4 == 0 ? "" : " ",
			    (unsigned long)buf[i], i % 4 == 3 ||
			    i == n / 8 - 1 ? "\n" : "");
	} else for (k = 0; k < cnt; k++) {
		/* (resident memory only, by what was ever written) */
		if ((vm[k].kve_protection & KVME_PROT_WRITE) == 0 ||
		    vm[k].kve_resident == 0 ||
		    vm[k].kve_end - vm[k].kve_start > (1UL << 30))
			continue;
		for (at = vm[k].kve_start; at < vm[k].kve_end; at += CHUNK) {
			len = vm[k].kve_end - at;
			n = get(at, buf, len < CHUNK ? len : CHUNK);
			for (i = 0; four && i + 1 < n / 4; i++)
				if (((uint32_t *)buf)[i] == (uint32_t)v &&
				    ((uint32_t *)buf)[i + 1] == (uint32_t)mask)
					printf("%#lx\n",
					    (unsigned long)(at + i * 4));
			for (i = 0; !four && i < n / 8; i++) {
				a = buf[i];
				if ((a & mask) == v)
					printf("%#lx\n",
					    (unsigned long)(at + i * 8));
			}
		}
	}
	if (ptrace(PT_DETACH, pid, (caddr_t)1, 0) != 0)
		err(1, "detach");
	return (0);
}
