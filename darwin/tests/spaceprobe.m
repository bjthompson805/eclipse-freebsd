/*
 * spaceprobe: the Spaces of each display as the Dock reads them
 * (CGSCopyManagedDisplaySpaces, which the Dock's DisplaySpaces is built
 * from and which it hands WallpaperAgent as display and first-Space
 * names), plus the active Space and the managed-display list.  SkyLight is
 * looked up at run time.  Build: sh foundtest.sh spaceprobe; run in the
 * Apple jail as the user, in the user's session (launchctl asuser).
 */
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <stdio.h>

int
main(void)
{
	@autoreleasepool {
		void *sl = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight",
		    RTLD_NOW);
		int (*conn)(void);
		CFArrayRef (*spaces)(int);
		CFArrayRef (*displays)(int);
		uint64_t (*active)(int);
		CFStringRef (*mainuuid)(int);
		int c;

		setvbuf(stdout, NULL, _IONBF, 0);
		if (sl == NULL) {
			printf("dlopen SkyLight: %s\n", dlerror());
			return (1);
		}
		conn = dlsym(sl, "SLSMainConnectionID");
		spaces = dlsym(sl, "SLSCopyManagedDisplaySpaces");
		displays = dlsym(sl, "SLSCopyManagedDisplays");
		active = dlsym(sl, "SLSGetActiveSpace");
		mainuuid = dlsym(sl, "SLSCopyActiveMenuBarDisplayIdentifier");
		if (conn == NULL || spaces == NULL) {
			printf("missing a function\n");
			return (1);
		}
		c = conn();
		printf("connection %d\n", c);
		if (active != NULL)
			printf("active space %llu\n",
			    (unsigned long long)active(c));
		if (mainuuid != NULL)
			printf("menu bar display %s\n",
			    [[(__bridge_transfer id)mainuuid(c) description]
			    UTF8String]);
		if (displays != NULL)
			printf("managed displays %s\n",
			    [[(__bridge_transfer id)displays(c) description]
			    UTF8String]);
		printf("managed display spaces %s\n",
		    [[(__bridge_transfer id)spaces(c) description] UTF8String]);
	}
	return (0);
}
