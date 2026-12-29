/*
 * mmap(2) of a dma-buf: a GEM buffer mapped through its dma-buf, as Chromium
 * does with the video frames it decodes, is the same memory as the buffer
 * mapped through the GPU's device, in either order, at an offset, and after
 * everything but the mapping is closed.
 *
 *	cc -O2 -Wall -I../../../graphics/mesa/include/drm-uapi -o dmabuftest dmabuftest.c
 *	./dmabuftest
 *
 * Prints PASS, or what failed and exits with 1.
 */
#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

#include "drm.h"
#include "asahi_drm.h"

#define	SIZE	0xa0000UL	/* an 854x480 NV12 frame */
#define	OFF	0x69000UL	/* its second plane */
#define	WORDS	(SIZE / sizeof(uint32_t))

static int fd;

static uint32_t
create(void)
{
	struct drm_asahi_gem_create c = { .size = SIZE };

	if (ioctl(fd, DRM_IOCTL_ASAHI_GEM_CREATE, &c) != 0)
		err(1, "GEM_CREATE");
	return (c.handle);
}

static int
export(uint32_t handle, uint32_t flags)
{
	struct drm_prime_handle p = { .handle = handle, .flags = flags };

	if (ioctl(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &p) != 0)
		err(1, "PRIME_HANDLE_TO_FD");
	return (p.fd);
}

/* A mapping that mmap() reports but that isn't there would be a SIGSEGV. */
static uint32_t *
map(int mfd, size_t size, int prot, off_t off, const char *what)
{
	char vec[SIZE / 4096];
	void *p;

	p = mmap(NULL, size, prot, MAP_SHARED, mfd, off);
	if (p == MAP_FAILED)
		err(1, "mmap %s", what);
	if (mincore(p, size, vec) != 0)
		err(1, "FAIL: mmap %s returned %p, where nothing is mapped",
		    what, p);
	return (p);
}

static uint32_t *
gem_map(uint32_t handle)
{
	struct drm_asahi_gem_mmap_offset m = { .handle = handle };

	if (ioctl(fd, DRM_IOCTL_ASAHI_GEM_MMAP_OFFSET, &m) != 0)
		err(1, "GEM_MMAP_OFFSET");
	return (map(fd, SIZE, PROT_READ | PROT_WRITE, m.offset, "GEM"));
}

static void
fill(volatile uint32_t *p, uint32_t seed)
{
	for (size_t i = 0; i < WORDS; i++)
		p[i] = seed + i;
}

static void
check(volatile uint32_t *p, size_t first, uint32_t seed, const char *what)
{
	for (size_t i = first; i < WORDS; i++)
		if (p[i - first] != seed + i)
			errx(1, "FAIL: %s: word %zu is %#x, not %#x", what, i,
			    p[i - first], (uint32_t)(seed + i));
}

int
main(void)
{
	struct drm_gem_close cl = { 0 };
	uint32_t *g, *d, *o, h;
	int dfd, ro;

	if ((fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC)) < 0)
		err(1, "renderD128");

	/* the dma-buf first: its mapping makes the VM object */
	h = create();
	dfd = export(h, DRM_CLOEXEC | DRM_RDWR);
	o = map(dfd, SIZE - OFF, PROT_READ | PROT_WRITE, OFF, "dma-buf at an offset");
	d = map(dfd, SIZE, PROT_READ | PROT_WRITE, 0, "dma-buf");
	g = gem_map(h);
	fill(d, 0x11000000);
	check(g, 0, 0x11000000, "dma-buf to GEM");
	check(o, OFF / 4, 0x11000000, "dma-buf to its offset");
	fill(g, 0x22000000);
	check(d, 0, 0x22000000, "GEM to dma-buf");

	/* the mapping keeps the buffer */
	munmap(g, SIZE);
	munmap(o, SIZE - OFF);
	close(dfd);
	cl.handle = h;
	if (ioctl(fd, DRM_IOCTL_GEM_CLOSE, &cl) != 0)
		err(1, "GEM_CLOSE");
	check(d, 0, 0x22000000, "dma-buf after close");
	munmap(d, SIZE);

	/* the GEM mapping first */
	h = create();
	g = gem_map(h);
	fill(g, 0x33000000);
	dfd = export(h, DRM_CLOEXEC | DRM_RDWR);
	d = map(dfd, SIZE, PROT_READ | PROT_WRITE, 0, "dma-buf after GEM");
	check(d, 0, 0x33000000, "GEM first");

	if (mmap(NULL, SIZE, PROT_READ, MAP_SHARED, dfd, 0x1000) != MAP_FAILED)
		errx(1, "FAIL: mapped past the end");
	munmap(d, SIZE);
	munmap(g, SIZE);
	close(dfd);

	/* read-only means that */
	h = create();
	ro = export(h, DRM_CLOEXEC);
	map(ro, SIZE, PROT_READ, 0, "read-only dma-buf");
	if (mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, ro, 0) !=
	    MAP_FAILED || errno != EACCES)
		errx(1, "FAIL: a read-only dma-buf mapped for writing");

	printf("PASS\n");
	return (0);
}
