/*
 * objcfind LIBRARY WORD...: every method of the classes in LIBRARY whose name
 * has one of the WORDs in it (case ignored), as objcmethods lists them.
 * Build: sh foundtest.sh objcfind; run in the Apple jail.
 */
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
list(Class c, char kind, char **words)
{
	unsigned int n, i;
	Method *ms = class_copyMethodList(c, &n);

	for (i = 0; i < n; i++)
		for (char **w = words; *w != NULL; w++)
			if (strcasestr(sel_getName(method_getName(ms[i])),
			    *w) != NULL) {
				printf("0x%llx %c[%s %s]\n",
				    (unsigned long long)(uintptr_t)
				    method_getImplementation(ms[i]) &
				    0x7fffffffffULL, kind, class_getName(c),
				    sel_getName(method_getName(ms[i])));
				break;
			}
	free(ms);
}

int
main(int argc, char **argv)
{
	const char **names;
	unsigned int n, i;
	Dl_info info;
	void *h;

	if (argc < 3) {
		fprintf(stderr, "usage: objcfind LIBRARY WORD...\n");
		return (2);
	}
	if ((h = dlopen(argv[1], RTLD_NOW)) == NULL) {
		fprintf(stderr, "%s\n", dlerror());
		return (1);
	}
	/* the images whose name ends as LIBRARY's does */
	const char *last = strrchr(argv[1], '/');
	for (const char **im = objc_copyImageNames(&n); n-- > 0; im++) {
		if (strstr(*im, last) == NULL)
			continue;
		names = objc_copyClassNamesForImage(*im, &i);
		while (i-- > 0) {
			Class c = objc_getClass(names[i]);

			if (c == NULL)
				continue;
			list(c, '-', argv + 2);
			list(object_getClass(c), '+', argv + 2);
		}
	}
	(void)info;
	return (0);
}
