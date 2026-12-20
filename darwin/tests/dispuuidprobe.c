/*
 * dispuuidprobe: the displays as CoreGraphics gives them: the main
 * display, each active display's bounds and UUID
 * (CGDisplayCreateUUIDFromDisplayID), which WallpaperAgent keys displays
 * by ("missing main display": no wallpaper, and no desktop ready), and
 * whether each is asleep, online and active, and the session dictionary
 * (WallpaperAgent waits for an awake display and a session on console).  The
 * functions are looked up at run time.  Build: sh semtest.sh
 * dispuuidprobe; run in the Apple jail as the user, in the session.
 */
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>

typedef struct { double x, y, w, h; } rect;

int
main(void)
{
	void *cg, *cf;
	uint32_t (*mainid)(void);
	int (*active)(uint32_t, uint32_t *, uint32_t *);
	rect (*bounds)(uint32_t);
	const void *(*mkuuid)(uint32_t);
	const void *(*uuidstr)(const void *, const void *);
	int (*cstr)(const void *, char *, long, uint32_t);
	int (*asleep)(uint32_t), (*online)(uint32_t), (*isactive)(uint32_t);
	const void *(*session)(void);
	void (*show)(const void *);
	uint32_t ids[16], n = 0, i;
	char buf[64];

	setvbuf(stdout, NULL, _IONBF, 0);
	cg = dlopen("/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics",
	    RTLD_NOW);
	cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation",
	    RTLD_NOW);
	mkuuid = dlsym(RTLD_DEFAULT, "CGDisplayCreateUUIDFromDisplayID");
	if (mkuuid == NULL)
		mkuuid = dlsym(dlopen("/System/Library/Frameworks/ColorSync.framework/ColorSync",
		    RTLD_NOW), "CGDisplayCreateUUIDFromDisplayID");
	mainid = dlsym(cg, "CGMainDisplayID");
	active = dlsym(cg, "CGGetActiveDisplayList");
	bounds = dlsym(cg, "CGDisplayBounds");
	uuidstr = dlsym(cf, "CFUUIDCreateString");
	cstr = dlsym(cf, "CFStringGetCString");
	if (mainid == NULL || active == NULL || bounds == NULL ||
	    mkuuid == NULL || uuidstr == NULL || cstr == NULL) {
		printf("missing a function\n");
		return (1);
	}
	asleep = dlsym(cg, "CGDisplayIsAsleep");
	online = dlsym(cg, "CGDisplayIsOnline");
	isactive = dlsym(cg, "CGDisplayIsActive");
	session = dlsym(cg, "CGSessionCopyCurrentDictionary");
	show = dlsym(cf, "CFShow");
	printf("main display %u\n", mainid());
	active(16, ids, &n);
	for (i = 0; i < n; i++) {
		rect r = bounds(ids[i]);
		const void *u = mkuuid(ids[i]);

		buf[0] = '\0';
		if (u != NULL)
			cstr(uuidstr(NULL, u), buf, sizeof(buf), 0x08000100);
		printf("display %u: %.0fx%.0f at %.0f,%.0f, uuid %s", ids[i],
		    r.w, r.h, r.x, r.y, u != NULL ? buf : "NULL");
		if (asleep != NULL && online != NULL && isactive != NULL)
			printf(", asleep %d online %d active %d",
			    asleep(ids[i]), online(ids[i]), isactive(ids[i]));
		printf("\n");
	}
	/* The session as CoreGraphics gives it (kCGSessionOnConsoleKey). */
	if (session != NULL && show != NULL) {
		const void *d = session();

		printf("session:\n");
		if (d != NULL)
			show(d);
		else
			printf("NULL\n");
	}
	return (0);
}
