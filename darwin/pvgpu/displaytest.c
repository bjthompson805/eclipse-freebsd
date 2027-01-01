/*
 * displaytest: darwin-display-host's display window (pvgpudisplay.c) without the
 * Apple jail, as a native FreeBSD program.  Two 1920x1080 surfaces of
 * 16K-aligned anonymous memory stand for WindowServer's two display
 * IOSurfaces; each gets a pattern, is made a buffer once (GEM_USERPTR,
 * dma-buf, linux-dmabuf) and the two are shown in turn at about 60 Hz,
 * the second one's pattern moving, so a stuck frame shows.  A 128x128
 * pointer surface with alpha (a ring, premultiplied) circles over it, as
 * WindowServer's layer 1.  The window's input (pointer, buttons,
 * scrolling, keys as HID usages) is printed.
 *
 * Run it against a nested compositor first (a failure there takes down
 * only that one): WAYLAND_DISPLAY=... ./displaytest [seconds [still]]
 *
 * With "still" one frame is shown and nothing after it, as macOS does when
 * nothing on its display changes: what the window shows when it is resized
 * or moved then is this side's to get right.
 */

#include <sys/mman.h>

#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

#define	PW	128		/* the pointer surface */
#define	PSIZE	LARGEPAGE	/* PW * PW * 4, one large page */

/* A ring, premultiplied BGRA: white inside a black edge, clear elsewhere. */
static void
fill_pointer(uint8_t *p)
{
	for (int y = 0; y < PW; y++)
		for (int x = 0; x < PW; x++) {
			int dx = x - PW / 2, dy = y - PW / 2;
			int r2 = dx * dx + dy * dy;
			uint32_t c = r2 > 40 * 40 ? 0 :
			    r2 > 34 * 34 ? 0xff000000u : r2 > 24 * 24 ?
			    0xffffffffu : 0;

			*(uint32_t *)(p + y * PW * 4 + x * 4) = c;
		}
}

static uint8_t *
largepage(size_t len)
{
	int fd = shm_create_largepage(SHM_ANON, O_RDWR, 1,
	    SHM_LARGEPAGE_ALLOC_DEFAULT, 0);
	uint8_t *p;

	len = (len + LARGEPAGE - 1) & ~(size_t)(LARGEPAGE - 1);
	if (fd < 0 || ftruncate(fd, len) != 0 || (p = mmap(NULL, len,
	    PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0)) == MAP_FAILED) {
		perror("displaytest: large-page memory");
		exit(1);
	}
	close(fd);
	return (p);
}

/* The window's input, as darwin-display-host would send it to the guest. */
static void
print_input(uint32_t disp, uint32_t kind, int64_t a, int64_t b, int64_t c)
{
	static int64_t lastx = -1, lasty = -1;

	switch (kind) {
	case PVD_INPUT_POINTER:
		/* motion only every 1/16 of the window, to keep it short */
		if (a / 4096 == lastx / 4096 && b / 4096 == lasty / 4096 &&
		    c == 0)
			return;
		lastx = a;
		lasty = b;
		printf("displaytest: pointer %.3f %.3f buttons 0x%jx\n",
		    a / 65536.0, b / 65536.0, (uintmax_t)c);
		break;
	case PVD_INPUT_SCROLL:
		printf("displaytest: scroll %.2f %.2f lines\n", a / 65536.0,
		    b / 65536.0);
		break;
	case PVD_INPUT_KEY:
		printf("displaytest: key usage %jd/0x%02jx %s\n", (intmax_t)a,
		    (intmax_t)b, c ? "down" : "up");
		break;
	case PVD_INPUT_SIZE:
		printf("displaytest: display %u: size %jdx%jd\n", disp,
		    (intmax_t)a, (intmax_t)b);
		break;
	}
}

int
main(int argc, char **argv)
{
	int seconds = argc > 1 ? atoi(argv[1]) : 5;
	uint8_t *mem[2], *pmem;
	int frames = seconds * 60;

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (pvd_init(print_input) != 0 || pvd_open(0, W, H) != 0) {
		fprintf(stderr, "displaytest: pvd_open failed\n");
		return (1);
	}
	for (int i = 0; i < 2; i++) {
		/*
		 * GEM_USERPTR takes physically contiguous 16K blocks only, as
		 * darwin.ko's surfaces are; anonymous memory usually is not.
		 * Large-page shared memory (64K pages) is.
		 */
		mem[i] = largepage(SIZE);
		fill(mem[i], 0, i);
		/* surface IDs as WindowServer's display pair */
		if (pvd_surface(0x61 + i, mem[i], SIZE, 0, STRIDE, W, H,
		    false) != 0) {
			fprintf(stderr, "displaytest: surface %d failed\n", i);
			return (1);
		}
	}
	pmem = largepage(PSIZE);
	fill_pointer(pmem);
	if (pvd_surface(0x25, pmem, PSIZE, 0, PW * 4, PW, PW, true) != 0) {
		fprintf(stderr, "displaytest: pointer surface failed\n");
		return (1);
	}
	if (argc > 2 && strcmp(argv[2], "still") == 0) {
		pvd_show(0, 0x61);
		pvd_pointer(0, 0x25, W / 2, H / 2, PW, PW);
		printf("displaytest: one frame, %d s\n", seconds);
		sleep(seconds);
		return (pvd_shown() == 1 ? 0 : 1);
	}
	printf("displaytest: three buffers made; showing %d frames\n", frames);
	for (int f = 0; f < frames; f++) {
		int i = f & 1;
		/* a circle of radius 400 around the middle, in 4 s */
		static const int8_t cs[16] = { 0, 38, 71, 92, 100, 92, 71, 38,
		    0, -38, -71, -92, -100, -92, -71, -38 };
		int k = f / 15 % 16;

		/* draw into the one not on screen, as WindowServer does */
		fill(mem[i], f * 4, i);
		pvd_show(0, 0x61 + i);
		pvd_pointer(0, f / 60 % 4 == 3 ? 0 : 0x25, /* hidden 1 s in 4 */
		    W / 2 - PW / 2 + cs[k] * 4, H / 2 - PW / 2 +
		    cs[(k + 4) % 16] * 4, PW, PW);
		nanosleep(&(struct timespec){ 0, 16666667 }, NULL);
	}
	printf("displaytest: %ju frames shown\n", (uintmax_t)pvd_shown());
	return (pvd_shown() == (uint64_t)frames ? 0 : 1);
}
