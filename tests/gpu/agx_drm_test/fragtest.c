/*
 * How long GEM_CREATE takes once physical memory is fragmented.
 *
 * GPU pages are aligned 16K blocks. This takes most of the free memory and
 * gives every other 4K page back, so there is much free memory and hardly a
 * free block of 16K, as after hours of builds. Then it makes 8 MB buffers,
 * the size of a window's, and prints how long they took. Exiting gives all of
 * the memory back.
 *
 * With a driver that searches memory for each block, every buffer takes
 * seconds, and so do the desktop's own while this runs.
 *
 *	cc -O2 -Wall -I../../../graphics/mesa/include/drm-uapi -o fragtest fragtest.c
 *	./fragtest [megabytes [seconds]]
 *
 * megabytes: how much to fragment, by default all but 1 GB of the free memory.
 * seconds: how long to keep it so afterwards, to try the desktop.
 *
 * Exits with 1 when a buffer took longer than 250 ms.
 */
#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <err.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "drm.h"
#include "asahi_drm.h"

#define	MB		(1024UL * 1024)
#define	KEEP_FREE	(1024 * MB)	/* never leave the system less */
#define	BUFFER		(8 * MB)
#define	BUFFERS		192		/* 1.5 GB, more than KEEP_FREE */
#define	TIME_LIMIT	20.0		/* s for all buffers */
#define	SLOW		0.25		/* s for one */

static double
now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (ts.tv_sec + ts.tv_nsec / 1e9);
}

static size_t
free_memory(void)
{
	u_int pages;
	size_t len = sizeof(pages);

	if (sysctlbyname("vm.stats.vm.v_free_count", &pages, &len, NULL, 0) != 0)
		err(2, "v_free_count");
	return ((size_t)pages * getpagesize());
}

/* Fills `size` bytes of shared memory and frees every other page of it. */
static size_t
fragment(size_t size)
{
	static char chunk[1024 * 1024];
	size_t page = getpagesize(), done;
	struct spacectl_range r;
	int fd;

	if ((fd = shm_open(SHM_ANON, O_RDWR, 0600)) < 0)
		err(2, "shm_open");
	if (ftruncate(fd, size) != 0)
		err(2, "ftruncate");
	memset(chunk, 0xa5, sizeof(chunk));
	for (done = 0; done + MB <= size && free_memory() > KEEP_FREE; done += MB)
		if (write(fd, chunk, MB) != (ssize_t)MB)
			err(2, "write");
	for (size_t off = page; off < done; off += 2 * page) {
		r.r_offset = off;
		r.r_len = page;
		if (fspacectl(fd, SPACECTL_DEALLOC, &r, 0, NULL) != 0)
			err(2, "fspacectl");
	}
	return (done);	/* fd stays open: closing it frees the rest */
}

int
main(int argc, char **argv)
{
	size_t size = argc > 1 ? strtoul(argv[1], NULL, 0) * MB : SIZE_MAX;
	size_t available = free_memory();
	double start, total = 0, worst = 0;
	int fd, i, slow = 0;

	if (size > available)
		size = available > KEEP_FREE ? available - KEEP_FREE : 0;
	if ((fd = open("/dev/dri/renderD128", O_RDWR)) < 0)
		err(2, "renderD128");
	size = fragment(size);
	printf("fragmented %zu MB, %zu MB free\n", size / MB, free_memory() / MB);

	for (i = 0; i < BUFFERS && total < TIME_LIMIT; i++) {
		struct drm_asahi_gem_create c = { .size = BUFFER };
		double t;

		start = now();
		if (ioctl(fd, DRM_IOCTL_ASAHI_GEM_CREATE, &c) != 0)
			err(2, "GEM_CREATE %d", i);
		t = now() - start;
		total += t;
		if (t > worst)
			worst = t;
		if (t > SLOW)
			slow++;
	}
	printf("%d buffers of 8 MB in %.2f s: %.1f ms each, %.1f ms at most, %d slow\n",
	    i, total, total / i * 1e3, worst * 1e3, slow);
	if (argc > 2) {
		printf("holding the memory for %s s\n", argv[2]);
		fflush(stdout);
		sleep(strtoul(argv[2], NULL, 0));
	}
	return (slow != 0);
}
