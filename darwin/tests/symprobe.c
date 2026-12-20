/*
 * symprobe SYMBOL...: where each symbol is (dlsym in the default
 * namespace, then dladdr): the image that exports it and the symbol's own
 * name there.  For a symbol Darling's libSystem lacks (metal-nt's
 * _os_crash_msg): which of Apple's libraries has it.  Build: sh semtest.sh
 * symprobe; run in the Apple jail.
 */
#include <dlfcn.h>
#include <stdio.h>

int
main(int argc, char **argv)
{
	Dl_info di;
	void *p;
	int i;

	for (i = 1; i < argc; i++) {
		p = dlsym(RTLD_DEFAULT, argv[i]);
		if (p == NULL) {
			printf("%s: not found\n", argv[i]);
			continue;
		}
		if (dladdr(p, &di) == 0) {
			printf("%s: %p, no image\n", argv[i], p);
			continue;
		}
		printf("%s: %p in %s (%s)\n", argv[i], p, di.dli_fname,
		    di.dli_sname != NULL ? di.dli_sname : "?");
	}
	return (0);
}
