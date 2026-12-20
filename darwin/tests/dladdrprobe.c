/*
 * dladdrprobe BASE ADDR...: the image and nearest symbol for addresses in
 * the shared cache, by dladdr.  BASE is where the crashed process had the
 * cache ("shared region at" in the kernel's log); each address is moved to
 * this process's own cache before dladdr names it.  Build: sh semtest.sh
 * dladdrprobe; run in the Apple jail.
 */
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

const void *_dyld_get_shared_cache_range(size_t *length);

int
main(int argc, char **argv)
{
	Dl_info di;
	uintptr_t a, base, mine;
	size_t len;
	int i;

	if (argc < 2)
		return (1);
	base = (uintptr_t)strtoull(argv[1], NULL, 16);
	mine = (uintptr_t)_dyld_get_shared_cache_range(&len);
	printf("cache here at %#lx, there at %#lx\n", (unsigned long)mine,
	    (unsigned long)base);

	/* the frameworks the frames are in, so dladdr knows them */
	dlopen("/System/Library/PrivateFrameworks/BoardServices.framework/BoardServices",
	    RTLD_NOW);
	dlopen("/System/Library/Frameworks/ExtensionFoundation.framework/ExtensionFoundation",
	    RTLD_NOW);
	for (i = 2; i < argc; i++) {
		a = (uintptr_t)strtoull(argv[i], NULL, 16) - base + mine;
		if (dladdr((void *)a, &di) == 0) {
			printf("%#lx: ?\n", (unsigned long)a);
			continue;
		}
		printf("%#lx: %s %s+%#lx\n", (unsigned long)a, di.dli_fname,
		    di.dli_sname != NULL ? di.dli_sname : "?",
		    (unsigned long)(a - (uintptr_t)(di.dli_saddr != NULL ?
		    di.dli_saddr : di.dli_fbase)));
	}
	return (0);
}
