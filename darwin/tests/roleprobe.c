/*
 * roleprobe [DISK...]: APFS.framework's APFSVolumeRole for each volume
 * (BSD name, "disk3s5" or "/dev/disk3s5"), the lookup CacheDelete's
 * GetAPFSVolumeRole makes for a path's volume; it failed for
 * /System/Volumes/Data, and the wallpaper extensions died of it.  The
 * function is looked up at run time (Darling's root has no APFS.framework).
 * Build: sh semtest.sh roleprobe; run in the Apple jail.
 */
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>

typedef int (*role_fn)(const char *, uint16_t *, void *);

int
main(int argc, char **argv)
{
	static const char *def[] = { "disk3s5", "/dev/disk3s5", "disk3s1",
	    "disk3s2", NULL };
	const char **disks = argc > 1 ? (const char **)argv + 1 : def;
	void *h;
	role_fn f;
	uint16_t role;
	int i, r;

	h = dlopen("/System/Library/PrivateFrameworks/APFS.framework/APFS",
	    RTLD_NOW);
	if (h == NULL) {
		printf("dlopen: %s\n", dlerror());
		return (1);
	}
	f = (role_fn)dlsym(h, "APFSVolumeRole");
	if (f == NULL) {
		printf("dlsym APFSVolumeRole: %s\n", dlerror());
		return (1);
	}
	for (i = 0; disks[i] != NULL; i++) {
		role = 0xffff;
		r = f(disks[i], &role, NULL);
		printf("%s: APFSVolumeRole %d (%#x), role %#x\n", disks[i], r,
		    r, role);
	}
	return (0);
}
