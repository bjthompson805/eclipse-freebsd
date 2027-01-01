/*
 * swaptest: a macOS program's memory keeps its contents while it is swapped
 * out again and again (sys/compat/darwin/darwin_idle.c). swaptest.sh sweeps
 * meanwhile. For SECS seconds:
 *  - quiet: memory with a pattern, checked every few seconds only;
 *  - forked: the same after a fork, half of it written by the child, which
 *    must not show in the parent, nor the parent's in the child;
 *  - busy: threads that count in pages of theirs without a pause, so pages
 *    are written to while they go out;
 *  - kernel: a file read into, and written from, memory that was swapped out.
 * Usage: swaptest SECS
 */
#include <sys/mman.h>
#include <sys/wait.h>

#include <pthread.h>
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
	unsigned long nq = 0, nf = 0, nk = 0, nb = 0;
	pthread_t t[THREADS];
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
	}
	waitpid(pid, &status, 0);
	printf("%d rounds\n", rounds);
	result("quiet memory", nq);
	result("after a fork, the parent's", nf);
	result("after a fork, the child's", status != 0);
	result("written to while it goes out", nb);
	result("read and written by the kernel", nk);
	return (failed != 0);
}
