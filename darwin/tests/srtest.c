/*
 * srtest: the shared region's pages stay each program's own, also with
 * shared page tables (vm.pmap.shared_tables, docs/shared-page-tables.md).
 *
 *   srtest                    each case below in a program of its own, that
 *                             changes pages of the dyld cache; meanwhile this
 *                             one and a third must see the old contents
 *   srtest stress SECS PROCS  PROCS programs compare pages with checksums;
 *                             run srevict on the host at the same time
 *   srtest storm N            N programs started, half of them killed
 *
 * The cases run in spawned programs, not forked ones: a forked child has
 * page tables of its own.
 * Build and run: sh srtest.sh (arm64e: others don't get the region).
 */
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#pragma clang diagnostic ignored "-Wdeprecated-declarations"	/* syscall */

#define	PG	16384UL
#define	SLOT	(2UL * 1024 * 1024)	/* what an L3 table maps */
#define	NSUM	8192			/* pages the stress test knows */
#define	SUMS	"/private/var/tmp/srtest.sums"

extern char **environ;
static const char *self;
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

static uint64_t
sum(uintptr_t a, size_t len)
{
	const volatile uint64_t *p = (const volatile uint64_t *)a;
	uint64_t h = 14695981039346656037ULL;
	size_t i;

	for (i = 0; i < len / 8; i++)
		h = (h ^ p[i]) * 1099511628211ULL;
	return (h);
}

/*
 * The largest mapping of the region with protection prot that can (may) or
 * can't be made writable.
 */
static int
largest(vm_prot_t prot, int may, uintptr_t *ap, size_t *lenp)
{
	mach_vm_address_t a = 0;
	mach_vm_size_t sz;
	vm_region_basic_info_data_64_t b;
	mach_msg_type_number_t cnt;
	mach_port_t obj;
	uint64_t start = 0;

	if (syscall(294, &start) != 0 || start == 0)
		return (-1);
	*lenp = 0;
	for (a = start; a < start + 0x200000000ULL; a += sz) {
		cnt = VM_REGION_BASIC_INFO_COUNT_64;
		if (mach_vm_region(mach_task_self(), &a, &sz,
		    VM_REGION_BASIC_INFO_64, (vm_region_info_t)&b, &cnt,
		    &obj) != KERN_SUCCESS)
			break;
		if (a < start + 0x200000000ULL && b.protection == prot &&
		    ((b.max_protection & VM_PROT_WRITE) != 0) == may &&
		    sz > *lenp) {
			*ap = a;
			*lenp = sz;
		}
	}
	return (*lenp >= 10 * SLOT ? 0 : -1);
}

/*
 * Whether a can be read or written.  The kernel's copies go through this
 * program's page tables with its rights, and fail without a signal.
 */
static int
readable(uintptr_t a)
{
	int fds[2], ok;

	if (pipe(fds) != 0)
		exit(1);
	ok = write(fds[1], (void *)a, 1) == 1;
	close(fds[0]);
	close(fds[1]);
	return (ok);
}

static int
writable(uintptr_t a)
{
	int fds[2], ok;

	if (pipe(fds) != 0 || write(fds[1], "x", 1) != 1)
		exit(1);
	ok = read(fds[0], (void *)a, 1) == 1;
	close(fds[0]);
	close(fds[1]);
	return (ok);
}

static int
unlockpage(uintptr_t a, size_t len)
{

	return (mach_vm_protect(mach_task_self(), a, len, 0,
	    VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) == KERN_SUCCESS);
}

static int
isall(uintptr_t a, int c)
{
	size_t i;

	for (i = 0; i < PG; i++)
		if (((volatile unsigned char *)a)[i] != c)
			return (0);
	return (1);
}

static int others(uintptr_t a, size_t len, uint64_t v);

/*
 * A case, on the page at t; its neighbours in the slot are to stay as they
 * are.  Returns 0 if this program sees what it should.
 */
static int
docase(const char *name, uintptr_t t)
{
	uintptr_t s = t & ~(SLOT - 1), a;
	uint64_t below, above, was;
	int fds[2], st;
	pid_t pid;
	void *m;

	below = sum(s, t - s);		/* the whole slot but t */
	above = sum(t + PG, s + SLOT - t - PG);
	was = sum(t, PG);
#define	CHECK(x) do {							\
	if (!(x)) {							\
		printf("  %s, line %d: %s\n", name, __LINE__, #x);	\
		return (1);						\
	}								\
} while (0)

	if (strcmp(name, "plain") == 0) {
		CHECK(!writable(t));
	} else if (strcmp(name, "write") == 0) {
		CHECK(unlockpage(t, PG));
		CHECK(sum(t, PG) == was);
		memset((void *)t, 0x5a, PG);
		CHECK(isall(t, 0x5a));
		CHECK(mprotect((void *)t, PG, PROT_READ) == 0);
		CHECK(isall(t, 0x5a) && !writable(t));
	} else if (strcmp(name, "machcopy") == 0) {
		m = mmap(NULL, PG, PROT_READ | PROT_WRITE,
		    MAP_ANON | MAP_PRIVATE, -1, 0);
		CHECK(m != MAP_FAILED);
		memset(m, 0x6b, PG);
		CHECK(mprotect(m, PG, PROT_READ) == 0);
		CHECK(unlockpage(t, PG));
		CHECK(mach_vm_copy(mach_task_self(), (mach_vm_address_t)m, PG,
		    t) == KERN_SUCCESS);
		CHECK(isall(t, 0x6b));
	} else if (strcmp(name, "mapover") == 0) {
		m = mmap((void *)t, PG, PROT_READ | PROT_WRITE,
		    MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0);
		CHECK(m == (void *)t && isall(t, 0));
		memset(m, 0x7c, PG);
		CHECK(isall(t, 0x7c));
	} else if (strcmp(name, "unmap") == 0) {
		CHECK(munmap((void *)t, PG) == 0);
		CHECK(!readable(t));
	} else if (strcmp(name, "none") == 0) {
		CHECK(mprotect((void *)t, PG, PROT_NONE) == 0);
		CHECK(!readable(t));
		CHECK(mprotect((void *)t, PG, PROT_READ) == 0);
		CHECK(sum(t, PG) == was);
	} else if (strcmp(name, "kernel") == 0) {
		/* the kernel can't write to it for us either */
		CHECK(pipe(fds) == 0 && write(fds[1], "xxxxxxxx", 8) == 8);
		CHECK(read(fds[0], (void *)t, 8) == -1 && errno == EFAULT);
		CHECK(sum(t, PG) == was);
	} else if (strcmp(name, "entry") == 0) {
		/*
		 * Written through a second mapping, while another program
		 * brings the old page back into the shared tables.
		 */
		memory_object_size_t n = PG;
		mach_vm_address_t w = 0;
		mach_port_t e;

		CHECK(mprotect((void *)t, PG, PROT_READ | PROT_WRITE) == 0);
		CHECK(sum(t, PG) == was);
		CHECK(mach_make_memory_entry_64(mach_task_self(), &n, t,
		    VM_PROT_READ | VM_PROT_WRITE, &e, MACH_PORT_NULL) ==
		    KERN_SUCCESS && n == PG);
		CHECK(sum(t, PG) == was);
		CHECK(mach_vm_map(mach_task_self(), &w, PG, 0,
		    VM_FLAGS_ANYWHERE, e, 0, FALSE, VM_PROT_READ |
		    VM_PROT_WRITE, VM_PROT_READ | VM_PROT_WRITE,
		    VM_INHERIT_DEFAULT) == KERN_SUCCESS);
		memset((void *)w, 0x44, PG);
		CHECK(others(t, PG, was) == 0);
		CHECK(isall(t, 0x44));
	} else if (strcmp(name, "inherit") == 0) {
		/* the same, written by a child that shares the page */
		CHECK(mach_vm_inherit(mach_task_self(), t, PG,
		    VM_INHERIT_SHARE) == KERN_SUCCESS);
		if ((pid = fork()) == 0) {
			if (mprotect((void *)t, PG, PROT_READ | PROT_WRITE) !=
			    0)
				_exit(1);
			memset((void *)t, 0x45, PG);
			_exit(0);
		}
		CHECK(waitpid(pid, &st, 0) == pid && st == 0);
		CHECK(others(t, PG, was) == 0);
		CHECK(isall(t, 0x45));
	} else if (strcmp(name, "fork") == 0) {
		if ((pid = fork()) == 0) {
			if (sum(t, PG) != was || !unlockpage(t, PG))
				_exit(1);
			memset((void *)t, 0x11, PG);
			_exit(isall(t, 0x11) && sum(s, t - s) == below ? 0 : 2);
		}
		CHECK(waitpid(pid, &st, 0) == pid && st == 0);
		CHECK(sum(t, PG) == was);
		CHECK(unlockpage(t, PG));
		memset((void *)t, 0x22, PG);
		if ((pid = fork()) == 0)
			_exit(isall(t, 0x22) && sum(s, t - s) == below ? 0 : 3);
		CHECK(waitpid(pid, &st, 0) == pid && st == 0);
	} else if (strcmp(name, "wide") == 0) {
		/* three slots, a byte in each page, and back */
		for (a = s + SLOT; a < s + 4 * SLOT; a += PG) {
			CHECK(unlockpage(a, PG));
			*(volatile char *)a ^= 1;
		}
		for (a = s + SLOT; a < s + 4 * SLOT; a += PG)
			*(volatile char *)a ^= 1;
	} else {
		CHECK(!"a known case");
	}
	CHECK(sum(s, t - s) == below);
	CHECK(sum(t + PG, s + SLOT - t - PG) == above);
	return (0);
}

static pid_t
spawn(const char *a1, const char *a2, const char *a3, const char *a4,
    const char *a5)
{
	const char *av[] = { self, a1, a2, a3, a4, a5, NULL };
	pid_t pid;
	int error;

	if ((error = posix_spawn(&pid, self, NULL, NULL, (char **)av,
	    environ)) != 0) {
		printf("spawn: %s\n", strerror(error));
		return (-1);
	}
	return (pid);
}

static int
status(pid_t pid)
{
	int st;

	if (pid == -1 || waitpid(pid, &st, 0) != pid)
		return (-1);
	return (WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st));
}

/* A program that says whether len bytes at a have checksum v. */
static int
others(uintptr_t a, size_t len, uint64_t v)
{
	char sa[32], sl[32], sv[32];

	snprintf(sa, sizeof(sa), "%#lx", (unsigned long)a);
	snprintf(sl, sizeof(sl), "%#lx", (unsigned long)len);
	snprintf(sv, sizeof(sv), "%#llx", (unsigned long long)v);
	return (status(spawn("sum", sa, sl, sv, NULL)));
}

static void
runcase(const char *name, uintptr_t t, const char *where)
{
	uintptr_t s = t & ~(SLOT - 1);
	char sa[32], fd1[16], fd2[16], what[128], c;
	int ready[2], go[2], mine, third;
	uint64_t was;
	pid_t pid;

	was = sum(s, 4 * SLOT);
	if (pipe(ready) != 0 || pipe(go) != 0)
		exit(1);
	/* this program's ends, or the others would keep them open */
	fcntl(ready[0], F_SETFD, FD_CLOEXEC);
	fcntl(go[1], F_SETFD, FD_CLOEXEC);
	snprintf(sa, sizeof(sa), "%#lx", (unsigned long)t);
	snprintf(fd1, sizeof(fd1), "%d", ready[1]);
	snprintf(fd2, sizeof(fd2), "%d", go[0]);
	pid = spawn("case", name, sa, fd1, fd2);
	close(ready[1]);
	close(go[0]);
	/* it has changed its pages and waits, or has ended early */
	(void)read(ready[0], &c, 1);
	mine = sum(s, 4 * SLOT) == was;
	third = others(s, 4 * SLOT, was) == 0;
	close(go[1]);
	snprintf(what, sizeof(what), "%s, %s: the program itself", name,
	    where);
	expect(status(pid) == 0, what);
	snprintf(what, sizeof(what), "%s, %s: others don't see it", name,
	    where);
	expect(mine && third && sum(s, 4 * SLOT) == was, what);
	close(ready[0]);
}

/* The i-th page of the stress test's: spread over a mapping. */
static uintptr_t
stresspage(uintptr_t a, size_t len, int i)
{

	return (((a + PG - 1) & ~(PG - 1)) + len / PG / (NSUM + 1) * i * PG);
}

/* Code, constants, and data that dyld makes writable for a moment. */
static int
areas(uintptr_t a[3], size_t len[3])
{

	if (largest(VM_PROT_READ | VM_PROT_EXECUTE, 0, &a[0], &len[0]) != 0 ||
	    largest(VM_PROT_READ, 0, &a[1], &len[1]) != 0 ||
	    largest(VM_PROT_READ, 1, &a[2], &len[2]) != 0) {
		printf("FAIL: no shared region, or not the usual one\n");
		return (-1);
	}
	return (0);
}

static int
stress(int secs, int procs)
{
	static uint64_t sums[2][NSUM];
	uintptr_t a[3];
	size_t len[3];
	char s1[16], s2[16];
	pid_t *pids;
	int bad = 0, fd, i, k;

	if (areas(a, len) != 0)
		return (1);
	for (k = 0; k < 2; k++)
		for (i = 0; i < NSUM; i++)
			sums[k][i] = sum(stresspage(a[k], len[k], i), PG);
	fd = open(SUMS, O_CREAT | O_TRUNC | O_WRONLY, 0600);
	if (write(fd, sums, sizeof(sums)) != sizeof(sums))
		return (1);
	close(fd);
	pids = calloc(procs, sizeof(*pids));
	snprintf(s1, sizeof(s1), "%d", secs);
	for (i = 0; i < procs; i++) {
		snprintf(s2, sizeof(s2), "%d", i);
		pids[i] = spawn("worker", s1, s2, NULL, NULL);
	}
	for (i = 0; i < procs; i++)
		if (status(pids[i]) != 0)
			bad++;
	unlink(SUMS);
	printf("%s: stress, %d s: %d of %d programs saw wrong contents or "
	    "crashed\n", bad == 0 ? "ok" : "FAIL", secs, bad, procs);
	return (bad != 0);
}

static int
worker(int secs, int seed)
{
	static uint64_t sums[2][NSUM];
	uintptr_t a[3], p;
	size_t len[3];
	time_t end = time(NULL) + secs;
	unsigned long n = 0;
	unsigned r = seed * 7919 + 1;
	int fd, i, k;

	if (areas(a, len) != 0)
		return (1);
	fd = open(SUMS, O_RDONLY);
	if (read(fd, sums, sizeof(sums)) != sizeof(sums))
		return (1);
	close(fd);
	while (time(NULL) < end) {
		r = r * 1103515245 + 12345;
		k = (r >> 16) & 1;
		i = (r >> 17) % NSUM;
		p = stresspage(a[k], len[k], i);
		if (sum(p, PG) != sums[k][i]) {
			printf("  worker %d: page %#lx is wrong, then %s\n",
			    seed, (unsigned long)p,
			    sum(p, PG) == sums[k][i] ? "right" : "wrong");
			return (1);
		}
		n++;
	}
	return (n == 0);
}

static int
storm(int n)
{
	pid_t pids[32];
	int bad = 0, i, j, k, st;

	for (i = 0; i < n; i += k) {
		k = n - i < 32 ? n - i : 32;
		for (j = 0; j < k; j++)
			pids[j] = spawn(j & 1 ? "nap" : "touch", NULL, NULL,
			    NULL, NULL);
		usleep((i / 32 % 8) * 3000);	/* at any point of their start */
		for (j = 0; j < k; j++) {
			if (j & 1)
				kill(pids[j], SIGKILL);
			st = status(pids[j]);
			if (st != (j & 1 ? 128 + SIGKILL : 0))
				bad++;
		}
	}
	printf("%s: storm: %d of %d programs ended wrongly\n",
	    bad == 0 ? "ok" : "FAIL", bad, n);
	return (bad != 0);
}

int
main(int argc, char **argv)
{
	/* the last six write, which only the data allows */
	static const char *cases[] = { "plain", "mapover", "unmap", "none",
	    "kernel", "write", "machcopy", "entry", "inherit",
	    "fork", "wide" };
	static const char *names[] = { "code", "constants", "data" };
	uintptr_t a[3], t;
	size_t len[3];
	uint64_t was;
	int i, k, rv;
	char c;

	self = argv[0];
	setvbuf(stdout, NULL, _IONBF, 0);

	if (argc == 6 && strcmp(argv[1], "case") == 0) {
		rv = docase(argv[2], strtoul(argv[3], NULL, 0));
		(void)write(atoi(argv[4]), "r", 1);
		(void)read(atoi(argv[5]), &c, 1);	/* until it's closed */
		return (rv);
	}
	if (argc == 5 && strcmp(argv[1], "sum") == 0)
		return (sum(strtoul(argv[2], NULL, 0), strtoul(argv[3], NULL,
		    0)) != strtoull(argv[4], NULL, 0));
	if (argc == 4 && strcmp(argv[1], "worker") == 0)
		return (worker(atoi(argv[2]), atoi(argv[3])));
	if (argc == 4 && strcmp(argv[1], "stress") == 0)
		return (stress(atoi(argv[2]), atoi(argv[3])));
	if (argc == 3 && strcmp(argv[1], "storm") == 0)
		return (storm(atoi(argv[2])));
	if (argc == 2 && strcmp(argv[1], "nap") == 0) {
		sleep(60);
		return (0);
	}

	if (areas(a, len) != 0)
		return (1);
	/* The middle of a slot, with four slots of the mapping to go. */
	for (k = 0; k < 3; k++)
		a[k] = ((a[k] + len[k] / 2) & ~(SLOT - 1)) + SLOT / 2;
	if (argc == 2 && strcmp(argv[1], "touch") == 0)
		return (sum(a[0], PG) == sum(a[1], PG));

	printf("code %#lx, constants %#lx, data %#lx\n", (unsigned long)a[0],
	    (unsigned long)a[1], (unsigned long)a[2]);
	for (i = 0; i < (int)(sizeof(cases) / sizeof(cases[0])); i++)
		for (k = i < 5 ? 0 : 2; k < 3; k++)
			runcase(cases[i], a[k], names[k]);

	/* exec with changed pages: the next program starts clean */
	t = a[2];
	was = sum(t, PG);
	if (fork() == 0) {
		char sa[32], sv[32];

		if (!unlockpage(t, PG))
			_exit(1);
		memset((void *)t, 0x33, PG);
		snprintf(sa, sizeof(sa), "%#lx", (unsigned long)t);
		snprintf(sv, sizeof(sv), "%#llx", (unsigned long long)was);
		execl(self, self, "sum", sa, "0x4000", sv, NULL);
		_exit(1);
	}
	wait(&rv);
	expect(rv == 0 && sum(t, PG) == was, "exec starts clean");

	printf("%d passed, %d failed\n", passed, failed);
	return (failed != 0);
}
