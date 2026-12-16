/*
 * displaytest: pvgpuhost's display window (pvgpudisplay.c) without the
 * Apple jail, as a native FreeBSD program.  Two 1920x1080 surfaces of
 * 16K-aligned anonymous memory stand for WindowServer's two display
 * IOSurfaces; each gets a pattern, is made a buffer once (GEM_USERPTR,
 * dma-buf, linux-dmabuf) and the two are shown in turn at about 60 Hz,
 * the second one's pattern moving, so a stuck frame shows.
 *
 * Run it against a nested compositor first (a failure there takes down
 * only that one): WAYLAND_DISPLAY=... ./displaytest [seconds]
 */

#include <sys/mman.h>

#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#include "pvgpudisplay.h"

#define W	1920
#define H	1080
#define STRIDE	(W * 4)
#define SIZE	((STRIDE * H + 0x3fff) & ~0x3fff)
#define LARGEPAGE	65536	/* hw.pagesizes[1] on arm64 */

/* BGRA in memory: XRGB8888 */
static void
fill(uint8_t *p, int shift, int band)
{
	for (int y = 0; y < H; y++)
		for (int x = 0; x < W; x++) {
			uint32_t c = 0xff000000u | ((x + shift) & 0xff) << 16 |
			    (y & 0xff) << 8 | (band ? 0xff : 0x40);

			if (((x + shift) / 120 + y / 120) % 2 == 0)
				c ^= 0x00ffffff;
			*(uint32_t *)(p + y * STRIDE + x * 4) = c;
		}
}

int
main(int argc, char **argv)
{
	int seconds = argc > 1 ? atoi(argv[1]) : 5;
	uint8_t *mem[2];
	int frames = seconds * 60;

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (pvd_open(W, H) != 0) {
		fprintf(stderr, "displaytest: pvd_open failed\n");
		return (1);
	}
	for (int i = 0; i < 2; i++) {
		/*
		 * GEM_USERPTR takes physically contiguous 16K blocks only, as
		 * darwin.ko's surfaces are; anonymous memory usually is not.
		 * Large-page shared memory (64K pages) is.
		 */
		size_t len = (SIZE + LARGEPAGE - 1) & ~(size_t)(LARGEPAGE - 1);
		int fd = shm_create_largepage(SHM_ANON, O_RDWR, 1,
		    SHM_LARGEPAGE_ALLOC_DEFAULT, 0);

		if (fd < 0 || ftruncate(fd, len) != 0 ||
		    (mem[i] = mmap(NULL, len, PROT_READ | PROT_WRITE,
		    MAP_SHARED, fd, 0)) == MAP_FAILED) {
			perror("displaytest: large-page memory");
			return (1);
		}
		close(fd);
		fill(mem[i], 0, i);
		/* surface IDs as WindowServer's display pair */
		if (pvd_surface(0x61 + i, mem[i], SIZE, 0, STRIDE, W, H) != 0) {
			fprintf(stderr, "displaytest: surface %d failed\n", i);
			return (1);
		}
	}
	printf("displaytest: two buffers made; showing %d frames\n", frames);
	for (int f = 0; f < frames; f++) {
		int i = f & 1;

		/* draw into the one not on screen, as WindowServer does */
		fill(mem[i], f * 4, i);
		pvd_show(0x61 + i);
		nanosleep(&(struct timespec){ 0, 16666667 }, NULL);
	}
	printf("displaytest: %ju frames shown\n", (uintmax_t)pvd_shown());
	return (pvd_shown() == (uint64_t)frames ? 0 : 1);
}
