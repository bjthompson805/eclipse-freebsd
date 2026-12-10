/*
 * scanout-dump: write what the display is scanning out (each active CRTC's
 * current framebuffer on card0) as a PPM. Run as root: GETFB2 returns
 * buffer handles only to the DRM master or root.
 * Usage: scanout-dump OUT.ppm [card] [scale]
 */
#include <sys/mman.h>
#include <err.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <drm_fourcc.h>

int
main(int argc, char **argv)
{
	const char *card = argc > 2 ? argv[2] : "/dev/dri/card0";
	int scale = argc > 3 ? atoi(argv[3]) : 2;
	drmModeResPtr res;
	drmModeCrtcPtr crtc = NULL;
	drmModeFB2Ptr fb;
	struct drm_mode_map_dumb md = { 0 };
	uint8_t *px;
	FILE *f;
	int fd, i, x, y;

	if ((fd = open(card, O_RDWR)) < 0)
		err(1, "%s", card);
	if ((res = drmModeGetResources(fd)) == NULL)
		err(1, "GetResources");
	for (i = 0; i < res->count_crtcs; i++) {
		crtc = drmModeGetCrtc(fd, res->crtcs[i]);
		if (crtc != NULL && crtc->buffer_id != 0)
			break;
		crtc = NULL;
	}
	if (crtc == NULL)
		errx(2, "no active CRTC");
	if ((fb = drmModeGetFB2(fd, crtc->buffer_id)) == NULL)
		err(1, "GetFB2 %u", crtc->buffer_id);
	if (fb->handles[0] == 0)
		errx(1, "no handle (not root?)");
	fprintf(stderr, "crtc %u fb %u %ux%u fmt %.4s pitch %u mod %#llx\n",
	    crtc->crtc_id, fb->fb_id, fb->width, fb->height,
	    (char *)&fb->pixel_format, fb->pitches[0],
	    (unsigned long long)fb->modifier);
	md.handle = fb->handles[0];
	if (drmIoctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &md) != 0)
		err(1, "MAP_DUMB");
	px = mmap(NULL, (size_t)fb->pitches[0] * fb->height, PROT_READ,
	    MAP_SHARED, fd, md.offset);
	if (px == MAP_FAILED)
		err(1, "mmap");
	if ((f = fopen(argv[1], "w")) == NULL)
		err(1, "%s", argv[1]);
	fprintf(f, "P6\n%u %u\n255\n", fb->width / scale, fb->height / scale);
	for (y = 0; y < (int)fb->height / scale; y++)
		for (x = 0; x < (int)fb->width / scale; x++) {
			uint8_t *p = px + (size_t)y * scale * fb->pitches[0] +
			    (size_t)x * scale * 4;
			fputc(p[2], f); fputc(p[1], f); fputc(p[0], f);
		}
	fclose(f);
	/* The DCP blends the top byte as alpha: report its histogram. */
	{
		size_t hist[4] = { 0 }, n = 0;
		for (y = 0; y < (int)fb->height; y += 4)
			for (x = 0; x < (int)fb->width; x += 4) {
				uint8_t a = px[(size_t)y * fb->pitches[0] +
				    (size_t)x * 4 + 3];
				hist[a == 0 ? 0 : a == 255 ? 3 : a < 128 ? 1 : 2]++;
				n++;
			}
		fprintf(stderr, "alpha: 0 %zu%%, 1-127 %zu%%, 128-254 %zu%%, "
		    "255 %zu%%\n", hist[0] * 100 / n, hist[1] * 100 / n,
		    hist[2] * 100 / n, hist[3] * 100 / n);
	}
	return (0);
}
