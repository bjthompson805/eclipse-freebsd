/*
 * reconfprobe DISPLAY DX DY: moves DISPLAY's origin by DX,DY for this
 * session only (a CoreGraphics display configuration, kCGConfigureForSession),
 * to see whether WallpaperAgent and the Dock react to a display
 * reconfiguration (WallpaperAgent never built its display list at login).
 * Run again with -DX -DY to move it back.  Build: sh semtest.sh
 * reconfprobe; run in the Apple jail as the user, in the session.
 */
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef struct { double x, y, w, h; } rect;

int
main(int argc, char **argv)
{
	void *cg = dlopen("/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics",
	    RTLD_NOW);
	int (*begin)(void **), (*origin)(void *, uint32_t, int32_t, int32_t);
	int (*complete)(void *, int);
	rect (*bounds)(uint32_t);
	void *cfg;
	uint32_t d;
	rect r;
	int e;

	if (argc < 4 || cg == NULL)
		return (1);
	begin = dlsym(cg, "CGBeginDisplayConfiguration");
	origin = dlsym(cg, "CGConfigureDisplayOrigin");
	complete = dlsym(cg, "CGCompleteDisplayConfiguration");
	bounds = dlsym(cg, "CGDisplayBounds");
	if (begin == NULL || origin == NULL || complete == NULL ||
	    bounds == NULL)
		return (1);
	d = (uint32_t)atoi(argv[1]);
	r = bounds(d);
	printf("display %u at %.0f,%.0f\n", d, r.x, r.y);
	if ((e = begin(&cfg)) != 0) {
		printf("begin: %d\n", e);
		return (1);
	}
	e = origin(cfg, d, (int32_t)r.x + atoi(argv[2]),
	    (int32_t)r.y + atoi(argv[3]));
	printf("origin: %d\n", e);
	e = complete(cfg, 1);	/* kCGConfigureForSession */
	r = bounds(d);
	printf("complete: %d, now at %.0f,%.0f\n", e, r.x, r.y);
	return (0);
}
