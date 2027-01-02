/*
 * swaptest: a macOS program's memory keeps its contents while it is swapped
 * out again and again (sys/compat/darwin/darwin_idle.c). swaptest.sh sweeps
 * meanwhile. For SECS seconds:
 *  - quiet: memory with a pattern, checked every few seconds only;
 *  - forked: the same after a fork, half of it written by the child, which
 *    must not show in the parent, nor the parent's in the child;
 *  - busy: threads that count in pages of theirs without a pause, so pages
 *    are written to while they go out;
 *  - kernel: a file read into, and written from, memory that was swapped out;
 *  - given back: pages given back and taken again as an allocator does it
 *    (MADV_FREE_REUSABLE, MADV_FREE_REUSE, MADV_ZERO), written to at once;
 *  - WebKit: its own allocator (fastMalloc), whose blocks threads hand to
 *    each other and free.  It traps, "Alloc bit not set", when a page of its
 *    bookkeeping loses its contents (Safari did, once, 2027-01-01).
 * Usage: swaptest SECS
 */
#include <sys/mman.h>
#include <sys/wait.h>

#include <dlfcn.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define	PG	16384UL
#define	QUIET	(128UL << 20)
#define	FORKED	(64UL << 20)
#define	KERNEL	(16UL << 20)
#define	THREADS	4
#define	BUSY	512UL			/* pages a thread */

static int failed;
static volatile int stop;

static void
result(const char *what, unsigned long bad)
{

	printf("%s: %s", bad == 0 ? "ok" : "FAILED", what);
	if (bad != 0)
		printf(": %lu wrong", bad);
	printf("\n");
	fflush(stdout);
	failed += bad != 0;
}

static uint64_t
word(uint64_t i, uint64_t seed)
{

	return ((i + seed) * 0x9e3779b97f4a7c15ULL);
}

static void
fill(uint64_t *p, size_t from, size_t to, uint64_t seed)
{
	size_t i;

	for (i = from / 8; i < to / 8; i++)
		p[i] = word(i, seed);
}

static unsigned long
wrong(const uint64_t *p, size_t from, size_t to, uint64_t seed)
{
	unsigned long n = 0;
	size_t i;

	for (i = from / 8; i < to / 8; i++)
		n += p[i] != word(i, seed);
	return (n);
}

static uint64_t *
memory(size_t size)
{
	void *p = mmap(NULL, size, PROT_READ | PROT_WRITE,
	    MAP_ANON | MAP_PRIVATE, -1, 0);

	if (p == MAP_FAILED) {
		perror("mmap");
		exit(1);
	}
	return (p);
}

/* Every word of every page counted up by one, over and over. */
static void *
busy(void *arg)
{
	volatile uint64_t *p = arg;
	unsigned long bad = 0;
	uint64_t round;
	size_t i, n = BUSY * PG / 8;

	for (round = 0; !stop; round++) {
		for (i = 0; i < n; i += 64) {
			bad += p[i] != round;
			p[i] = round + 1;
		}
		usleep((round % 8) * 200000);	/* long enough to go out */
	}
	return ((void *)bad);
}

#ifndef MADV_ZERO
#define	MADV_ZERO	11
#endif
#define	GIVEN	1024UL			/* pages a thread */
#define	SLOTS	40000UL			/* WebKit's blocks */

static uint32_t
next(uint32_t *r)
{

	*r ^= *r << 13;
	*r ^= *r >> 17;
	return (*r ^= *r << 5);
}

/*
 * Pages in use hold their number and a count, in two places (two of our
 * 4 KB pages); others were given back, and may hold that or zeros.
 */
static void *
given(void *arg)
{
	volatile uint64_t *p = arg, *q;
	static _Thread_local uint64_t count[GIVEN];	/* 0: given back */
	unsigned long bad = 0;
	uint32_t r = (uint32_t)((uintptr_t)arg >> 14) | 1;
	uint64_t c, n = 0;
	size_t i, k;
	int how;

	while (!stop) {
		for (k = 0; k < GIVEN; k++) {
			i = next(&r) % GIVEN;
			q = p + i * (PG / 8);
			if ((c = count[i]) != 0) {
				bad += q[0] != c + i || q[1000] != c * 3;
				how = next(&r) % 4;
				if (how == 0) {
					madvise((void *)q, PG,
					    MADV_FREE_REUSABLE);
					count[i] = 0;
					continue;
				}
				if (how == 1 && madvise((void *)q, PG,
				    MADV_ZERO) == 0)
					bad += q[0] != 0 || q[1000] != 0;
			} else
				madvise((void *)q, PG, MADV_FREE_REUSE);
			count[i] = ++n;
			q[0] = n + i;
			q[1000] = n * 3;
		}
		usleep((next(&r) % 8) * 100000);
	}
	return ((void *)bad);
}

static _Atomic(uint64_t *) slots[SLOTS];
static void *(*wk_malloc)(size_t);
static void (*wk_free)(void *);

/* A block: its size in words, then words made from its address. */
static void *
webkit(void *arg)
{
	uint32_t r = (uint32_t)(uintptr_t)arg * 2654435761U | 1;
	unsigned long bad = 0;
	uint64_t *b, j, n;
	size_t k, span;

	while (!stop) {
		/* now many, now few: pages become empty and are given back */
		span = next(&r) % 3 == 0 ? SLOTS : SLOTS / 16;
		for (k = 0; k < SLOTS; k++) {
			b = NULL;
			if (next(&r) % 5 < 2) {
				n = 2 + next(&r) % (next(&r) % 16 ? 30 : 1500);
				b = wk_malloc(n * 8);
				b[0] = n;
				for (j = 1; j < n; j++)
					b[j] = word(j, (uintptr_t)b);
			}
			b = atomic_exchange(&slots[next(&r) % span], b);
			if (b == NULL)
				continue;
			n = b[0];
			if (n < 2 || n > 1502) {
				bad++;
				continue;
			}
			for (j = 1; j < n; j++)
				bad += b[j] != word(j, (uintptr_t)b);
			wk_free(b);
		}
		usleep((next(&r) % 8) * 100000);
	}
	return ((void *)bad);
}

static unsigned long
kernel(uint64_t *p, uint64_t seed)
{
	char name[] = "/private/var/tmp/swaptest.XXXXXX";
	unsigned long bad;
	int fd = mkstemp(name);

	if (fd == -1)
		return (1);
	unlink(name);
	bad = pwrite(fd, p, KERNEL, 0) != (ssize_t)KERNEL;
	memset(p, 0, KERNEL);
	sleep(4);
	bad += pread(fd, p, KERNEL, 0) != (ssize_t)KERNEL;
	close(fd);
	return (bad + wrong(p, 0, KERNEL, seed));
}

int
main(int argc, char **argv)
{
	uint64_t *quiet = memory(QUIET), *forked = memory(FORKED);
	uint64_t *k = memory(KERNEL);
	unsigned long nq = 0, nf = 0, nk = 0, nb = 0, ng = 0, nw = 0;
	pthread_t t[THREADS], g[THREADS], w[THREADS];
	void *jsc;
	time_t end = time(NULL) + (argc > 1 ? atoi(argv[1]) : 30);
	void *bad;
	pid_t pid;
	int i, status, rounds = 0;

	fill(quiet, 0, QUIET, 1);
	fill(forked, 0, FORKED, 2);
	fill(k, 0, KERNEL, 3);
	if ((pid = fork()) == 0) {
		fill(forked, 0, FORKED / 2, 4);
		while (time(NULL) < end) {
			sleep(5);
			nf += wrong(forked, 0, FORKED / 2, 4);
			nf += wrong(forked, FORKED / 2, FORKED, 2);
		}
		_exit(nf != 0);
	}
	for (i = 0; i < THREADS; i++)
		pthread_create(&t[i], NULL, busy, memory(BUSY * PG));
	for (i = 0; i < THREADS; i++)
		pthread_create(&g[i], NULL, given, memory(GIVEN * PG));
	jsc = dlopen("/System/Library/Frameworks/JavaScriptCore.framework/"
	    "JavaScriptCore", RTLD_NOW);
	if (jsc == NULL || (wk_malloc = (void *(*)(size_t))dlsym(jsc,
	    "_ZN3WTF10fastMallocEm")) == NULL || (wk_free =
	    (void (*)(void *))dlsym(jsc, "_ZN3WTF8fastFreeEPv")) == NULL) {
		printf("no WebKit allocator: %s\n", dlerror());
		return (1);
	}
	for (i = 0; i < THREADS; i++)
		pthread_create(&w[i], NULL, webkit, (void *)(uintptr_t)(i + 1));
	while (time(NULL) < end) {
		nk += kernel(k, 3);
		sleep(3);
		nq += wrong(quiet, 0, QUIET, 1);
		nf += wrong(forked, 0, FORKED, 2);
		rounds++;
	}
	stop = 1;
	for (i = 0; i < THREADS; i++) {
		pthread_join(t[i], &bad);
		nb += (unsigned long)bad;
		pthread_join(g[i], &bad);
		ng += (unsigned long)bad;
		pthread_join(w[i], &bad);
		nw += (unsigned long)bad;
	}
	waitpid(pid, &status, 0);
	printf("%d rounds\n", rounds);
	result("quiet memory", nq);
	result("after a fork, the parent's", nf);
	result("after a fork, the child's", status != 0);
	result("written to while it goes out", nb);
	result("read and written by the kernel", nk);
	result("given back and taken again", ng);
	result("WebKit's allocator", nw);
	return (failed != 0);
}
