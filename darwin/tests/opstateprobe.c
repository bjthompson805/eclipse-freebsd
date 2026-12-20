/*
 * opstateprobe: WindowServer's operation states, SLSServerOperationState(0
 * to 15).  WallpaperAgent's DisplayAvailabilityObserver takes state 2 as
 * "displays asleep" and shows no wallpaper (and the Dock never reports the
 * desktop ready) while it is set.  Build: sh semtest.sh opstateprobe; run
 * in the Apple jail as the user, in the session (launchctl asuser).
 */
#include <dlfcn.h>
#include <stdio.h>

int
main(void)
{
	void *sl = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight",
	    RTLD_NOW);
	int (*state)(int);
	int i;

	if (sl == NULL || (state = dlsym(sl, "SLSServerOperationState")) ==
	    NULL) {
		printf("no SLSServerOperationState\n");
		return (1);
	}
	for (i = 0; i < 16; i++)
		printf("state %d: %d\n", i, state(i));
	return (0);
}
