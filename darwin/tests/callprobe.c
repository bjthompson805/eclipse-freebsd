/*
 * callprobe LIBRARY SYMBOL...: every call LIBRARY's code makes to each
 * SYMBOL (dlsym's), with the address of the call, for codeprobe to read
 * around.  Calls are followed through the shared cache's stubs.  With no
 * SYMBOL: every imported function its code calls, and how often.  For
 * learning which kernel service a framework uses for something.
 * Build: sh semtest.sh callprobe; run in the Apple jail.
 */
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <mach-o/loader.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define	STRIP(p)	((uintptr_t)(p) & 0x00007fffffffffffUL)
#define	MAXT		4096

static uintptr_t
adrp(uintptr_t a, uint32_t w)
{

	return ((a & ~0xfffUL) + ((((int64_t)(((w >> 5) & 0x7ffff) << 2 |
	    ((w >> 29) & 3))) << 43) >> 31));
}

/* Where a call to a ends up: a stub's target, or a itself. */
static uintptr_t
follow(uintptr_t a)
{
	const uint32_t *w;
	uintptr_t p;
	int i;

	for (i = 0; i < 4; i++) {
		w = (const uint32_t *)a;
		if ((w[0] & 0x9f00001e) != 0x90000010)	/* adrp x16/x17 */
			return (a);
		p = adrp(a, w[0]);
		if ((w[1] & 0xffc00000) == 0xf9400000) {
			a = STRIP(*(uintptr_t *)(p + ((w[1] >> 10) & 0xfff) *
			    8));
		} else if ((w[1] & 0xffc00000) == 0x91000000) {
			p += (w[1] >> 10) & 0xfff;
			/* br x16/x17 at once: the address; else a pointer's */
			a = (w[2] & 0xffffffdf) == 0xd61f0200 ? p :
			    STRIP(*(uintptr_t *)p);
		} else
			return (a);
	}
	return (a);
}

int
main(int argc, char **argv)
{
	static uintptr_t seen[MAXT];
	static int count[MAXT];
	const struct mach_header_64 *mh = NULL;
	const uint32_t *w;
	uintptr_t want[64], base, pc, t;
	unsigned long size, i;
	Dl_info di, me;
	int j, n = 0;

	if (argc < 2 || argc > 64)
		return (2);
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (dlopen(argv[1], RTLD_NOW) == NULL) {
		printf("dlopen: %s\n", dlerror());
		return (1);
	}
	for (i = 0; i < _dyld_image_count(); i++)
		if (strcmp(_dyld_get_image_name(i), argv[1]) == 0)
			mh = (const void *)_dyld_get_image_header(i);
	if (mh == NULL) {
		printf("%s isn't among the images\n", argv[1]);
		return (1);
	}
	w = (const uint32_t *)getsectiondata(mh, "__TEXT", "__text", &size);
	base = (uintptr_t)w;
	printf("text at %#lx, %#lx bytes\n", (unsigned long)base, size);
	for (j = 2; j < argc; j++) {
		want[j] = STRIP(dlsym(RTLD_DEFAULT, argv[j]));
		if (want[j] == 0)
			printf("no %s\n", argv[j]);
	}
	for (i = 0; i < size / 4; i++) {
		if ((w[i] & 0x7c000000) != 0x14000000)	/* b, bl */
			continue;
		pc = base + i * 4;
		t = pc + (((int64_t)(w[i] & 0x3ffffff) << 38) >> 36);
		if (t >= base && t < base + size)
			continue;
		t = follow(t);
		for (j = 2; j < argc; j++)
			if (want[j] != 0 && t == want[j])
				printf("%s: %#lx (+%#lx)\n", argv[j],
				    (unsigned long)pc,
				    (unsigned long)(pc - base));
		if (argc > 2)
			continue;
		for (j = 0; j < n && seen[j] != t; j++)
			;
		if (j == n && n < MAXT)
			seen[n++] = t;
		if (j < MAXT)
			count[j]++;
	}
	for (j = 0; j < n; j++) {
		if (dladdr((void *)seen[j], &di) == 0)
			continue;
		if (dladdr((const void *)mh, &me) != 0 &&
		    di.dli_fbase == me.dli_fbase)
			continue;
		printf("%5d %s%s\n", count[j], di.dli_sname != NULL ?
		    di.dli_sname : "?", (uintptr_t)di.dli_saddr == seen[j] ?
		    "" : " (inside)");
	}
	return (0);
}
