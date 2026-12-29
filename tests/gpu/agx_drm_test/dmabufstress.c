/*
 * Maps and unmaps the same few buffers from many threads of two processes,
 * through dma-bufs and the GPU's device, so that one's first mapping meets
 * the end of another's last. The kernel shares one VM object between them.
 *
 * A kernel that gets this wrong panics or hangs: save your work first.
 *
 *	cc -O2 -Wall -pthread -I../../../graphics/mesa/include/drm-uapi -o dmabufstress dmabufstress.c
 *	./dmabufstress [seconds]	(30 by default)
 *
 * Prints PASS and the number of mappings, or what failed and exits with 1.
 */
#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <err.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#include "drm.h"
#include "asahi_drm.h"

#define	SIZE	0xa0000UL
#define	BUFFERS	2		/* few, so that the threads meet */
#define	THREADS	4		/* in each process */

static int fd, dfd[BUFFERS];
static off_t gem[BUFFERS];
static time_t end;
static atomic_ulong count;

static time_t
now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (ts.tv_sec);
}

static void *
worker(void *arg)
{
	unsigned seed = (uintptr_t)arg + getpid();
	volatile uint32_t *p;

	while (now() < end) {
		for (int i = 0; i < 100; i++) {
			unsigned b = rand_r(&seed) % BUFFERS;
			int dev = rand_r(&seed) % 4 == 0;
			size_t w = rand_r(&seed) % (SIZE / 4);

			p = mmap(NULL, SIZE, PROT_READ | PROT_WRITE,
			    MAP_SHARED, dev ? fd : dfd[b], dev ? gem[b] : 0);
			if (p == MAP_FAILED)
				err(1, "FAIL: mmap %s", dev ? "GEM" : "dma-buf");
			/* each word only ever holds its own value */
			p[w] = b << 24 | w;
			if (p[w] != (b << 24 | w))
				errx(1, "FAIL: buffer %u word %zu is %#x", b,
				    w, p[w]);
			if (munmap((void *)(uintptr_t)p, SIZE) != 0)
				err(1, "munmap");
			atomic_fetch_add(&count, 1);
		}
	}
	return (NULL);
}

int
main(int argc, char **argv)
{
	pthread_t t[THREADS];
	int status = 0;
	pid_t pid;

	end = now() + (argc > 1 ? atoi(argv[1]) : 30);
	if ((fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC)) < 0)
		err(1, "renderD128");
	for (int i = 0; i < BUFFERS; i++) {
		struct drm_asahi_gem_create c = { .size = SIZE };
		struct drm_asahi_gem_mmap_offset m = { 0 };
		struct drm_prime_handle h = { .flags = DRM_CLOEXEC | DRM_RDWR };

		if (ioctl(fd, DRM_IOCTL_ASAHI_GEM_CREATE, &c) != 0)
			err(1, "GEM_CREATE");
		m.handle = h.handle = c.handle;
		if (ioctl(fd, DRM_IOCTL_ASAHI_GEM_MMAP_OFFSET, &m) != 0 ||
		    ioctl(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &h) != 0)
			err(1, "export");
		gem[i] = m.offset;
		dfd[i] = h.fd;
	}
	if ((pid = fork()) < 0)
		err(1, "fork");
	for (uintptr_t i = 0; i < THREADS; i++)
		if (pthread_create(&t[i], NULL, worker, (void *)i) != 0)
			errx(1, "pthread_create");
	for (int i = 0; i < THREADS; i++)
		pthread_join(t[i], NULL);
	if (pid == 0)
		return (0);
	if (waitpid(pid, &status, 0) != pid || status != 0)
		errx(1, "FAIL: the other process, status %#x", status);
	printf("PASS: %lu mappings in this process\n", atomic_load(&count));
	return (0);
}
