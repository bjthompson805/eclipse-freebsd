/*
 * objcmethods LIBRARY CLASS...: the classes' methods, with the address of
 * each one's code (codeprobe reads it) and its type.
 * Build: sh foundtest.sh objcmethods; run in the Apple jail.
 */
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <stdlib.h>

static void
list(Class c, char kind)
{
	unsigned int n, i;
	Method *ms = class_copyMethodList(c, &n);

	for (i = 0; i < n; i++)
		printf("0x%llx %c[%s %s] %s\n",
		    (unsigned long long)(uintptr_t)
		    method_getImplementation(ms[i]) & 0x7fffffffffULL, kind,
		    class_getName(c), sel_getName(method_getName(ms[i])),
		    method_getTypeEncoding(ms[i]));
	free(ms);
}

int
main(int argc, char **argv)
{
	Class c;
	int i;

	if (argc < 3) {
		fprintf(stderr, "usage: objcmethods LIBRARY CLASS...\n");
		return (2);
	}
	if (dlopen(argv[1], RTLD_NOW) == NULL) {
		fprintf(stderr, "%s\n", dlerror());
		return (1);
	}
	for (i = 2; i < argc; i++) {
		if ((c = objc_getClass(argv[i])) == Nil) {
			printf("%s: no such class\n", argv[i]);
			continue;
		}
		list(object_getClass(c), '+');
		list(c, '-');
	}
	return (0);
}
