/*
 * cdprobe [PATH]: CacheDelete's volume for a path (CacheDeleteVolume), as
 * the wallpaper extensions make it to watch their assets: it failed for
 * /System/Volumes/Data ("GetAPFSVolumeRole error", "Unable to make
 * CacheDeleteVolume"), and the extension died of the nil.  Lists the
 * class's methods, then calls each constructor that takes a path.  The
 * class is looked up at run time (Darling's root has no CacheDelete).
 * Build: sh foundtest.sh cdprobe; run in the Apple jail as the user.
 */
#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static void
list(Class c, const char *kind)
{
	unsigned int i, n;
	Method *m = class_copyMethodList(c, &n);

	for (i = 0; i < n; i++)
		printf("  %s%s\n", kind, sel_getName(method_getName(m[i])));
	free(m);
}

int
main(int argc, char **argv)
{
	@autoreleasepool {
		const char *path = argc > 1 ? argv[1] : "/System/Volumes/Data";
		Class c;
		id v;

		setvbuf(stdout, NULL, _IONBF, 0);
		if (dlopen("/System/Library/PrivateFrameworks/CacheDelete.framework/CacheDelete",
		    RTLD_NOW) == NULL) {
			printf("dlopen: %s\n", dlerror());
			return (1);
		}
		c = objc_getClass("CacheDeleteVolume");
		if (c == Nil) {
			printf("no CacheDeleteVolume\n");
			return (1);
		}
		printf("uid %d, CacheDeleteVolume:\n", getuid());
		list(object_getClass(c), "+");
		list(c, "-");
		const char *ctors[] = { "volumeWithPath:", "volumeWithMountpoint:",
		    "volumeWithPath:validate:", NULL };
		for (int i = 0; ctors[i] != NULL; i++) {
			SEL s = sel_registerName(ctors[i]);
			if (![c respondsToSelector:s])
				continue;
			if (strchr(strchr(ctors[i], ':') + 1, ':') != NULL)
				v = ((id (*)(id, SEL, id, BOOL))objc_msgSend)(c, s,
				    @(path), YES);
			else
				v = ((id (*)(id, SEL, id))objc_msgSend)(c, s, @(path));
			printf("+%s %s -> %s\n", ctors[i], path,
			    v != nil ? [[v description] UTF8String] : "nil");
		}
	}
	return (0);
}
