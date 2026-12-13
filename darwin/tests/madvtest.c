/*
 * madvtest: madvise(2) as darwin.ko answers it, MADV_ZERO (11) above all:
 * libmalloc's xzm clears a reused chunk with it and bzeroes the chunk
 * itself only if the call fails, so a success must leave zeros.  Zeroed
 * pages read back 0 and their neighbours keep their data; memory from
 * mach_vm_allocate, pages never touched and swapped-out-or-not alike.
 * Copy-on-write memory (after fork) is refused with ENOTSUP, as xnu does,
 * and keeps its data; read-only or executable memory EPERM, a hole EINVAL,
 * unknown advice EINVAL.
 */
#include <errno.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define	D_MADV_ZERO	11

static int passed, failed;

static void
expect(int ok, const char *what)
{
	printf("%s: %s\n", ok ? "ok" : "FAIL", what);
	if (ok)
		passed++;
	else
		failed++;
}

/* 0 or errno */
static int
madv(void *addr, size_t len, int advice)
{
	return (madvise(addr, len, advice) == 0 ? 0 : errno);
}

static int
all(const unsigned char *p, size_t n, unsigned char c)
{
	size_t i;

	for (i = 0; i < n; i++)
		if (p[i] != c)
			return (0);
	return (1);
}

int
main(void)
{
	size_t pg = getpagesize();
	mach_vm_address_t va = 0;
	unsigned char *p, *q;
	pid_t pid;
	int st;

	setvbuf(stdout, NULL, _IONBF, 0);

	/* anonymous memory: the middle two of four pages */
	p = mmap(NULL, 4 * pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON,
	    -1, 0);
	memset(p, 0xab, 4 * pg);
	expect(madv(p + pg, 2 * pg, D_MADV_ZERO) == 0, "MADV_ZERO succeeds");
	expect(all(p + pg, 2 * pg, 0), "its pages read back zero");
	expect(all(p, pg, 0xab) && all(p + 3 * pg, pg, 0xab),
	    "the pages around them keep their data");
	memset(p + pg, 0xcd, pg);
	expect(all(p + pg, pg, 0xcd), "a zeroed page can be written again");
	expect(madv(p, 4 * pg, D_MADV_ZERO) == 0 && all(p, 4 * pg, 0),
	    "MADV_ZERO of the whole mapping");

	/* never touched */
	q = mmap(NULL, 2 * pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON,
	    -1, 0);
	expect(madv(q, 2 * pg, D_MADV_ZERO) == 0 && all(q, 2 * pg, 0),
	    "memory never touched");
	munmap(q, 2 * pg);

	/* mach_vm_allocate, as xzm gets its segments */
	(void)mach_vm_allocate(mach_task_self(), &va, 8 * pg,
	    VM_FLAGS_ANYWHERE);
	q = (unsigned char *)va;
	memset(q, 0x5a, 8 * pg);
	expect(madv(q + 2 * pg, 5 * pg, D_MADV_ZERO) == 0 &&
	    all(q + 2 * pg, 5 * pg, 0) && all(q, 2 * pg, 0x5a) &&
	    all(q + 7 * pg, pg, 0x5a), "mach_vm_allocate memory");
	/* a range over two entries (different protections in between) */
	mprotect(q + 4 * pg, pg, PROT_READ);
	mprotect(q + 4 * pg, pg, PROT_READ | PROT_WRITE);
	memset(q, 0x5a, 8 * pg);
	expect(madv(q, 8 * pg, D_MADV_ZERO) == 0 && all(q, 8 * pg, 0),
	    "a range over several map entries");

	/* copy-on-write after fork: refused, nothing lost */
	memset(p, 0x77, 4 * pg);
	if ((pid = fork()) == 0)
		_exit(madv(p, 4 * pg, D_MADV_ZERO) == ENOTSUP &&
		    all(p, 4 * pg, 0x77) ? 0 : 1);
	waitpid(pid, &st, 0);
	expect(WIFEXITED(st) && WEXITSTATUS(st) == 0,
	    "copy-on-write memory in the child: ENOTSUP, data kept");
	expect(madv(p, 4 * pg, D_MADV_ZERO) == ENOTSUP && all(p, 4 * pg, 0x77),
	    "copy-on-write memory in the parent: ENOTSUP, data kept");
	munmap(p, 4 * pg);

	/* protections, holes, advice */
	p = mmap(NULL, 2 * pg, PROT_READ, MAP_PRIVATE | MAP_ANON, -1, 0);
	expect(madv(p, 2 * pg, D_MADV_ZERO) == EPERM, "read-only: EPERM");
	mprotect(p, 2 * pg, PROT_READ | PROT_WRITE | PROT_EXEC);
	expect(madv(p, 2 * pg, D_MADV_ZERO) == EPERM, "executable: EPERM");
	mprotect(p, 2 * pg, PROT_READ | PROT_WRITE);
	munmap(p + pg, pg);
	expect(madv(p, 2 * pg, D_MADV_ZERO) == EINVAL, "a hole: EINVAL");
	expect(madv(p, pg, 99) == EINVAL, "unknown advice: EINVAL");
	expect(madv(p, pg, MADV_FREE) == 0 && madv(p, pg, 7) == 0 &&
	    madv(p, pg, 8) == 0, "MADV_FREE, FREE_REUSABLE, FREE_REUSE");
	munmap(p, pg);

	printf("madvtest: %d/%d passed\n", passed, passed + failed);
	return (failed != 0);
}
