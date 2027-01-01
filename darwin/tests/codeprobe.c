/*
 * codeprobe LIBRARY SYMBOL [BYTES]: the code of SYMBOL (or of a method,
 * "-[CLASS METHOD]", or of an address given as 0x..., this process's own)
 * as hex words for llvm-objdump, then
 * each call target and each adrp/add or adrp/ldr reference named: calls
 * through the shared cache's stubs are followed to the function they reach,
 * addresses are named by dladdr, and strings are printed.  For reading
 * what an Apple framework function waits for, when its log says nothing.
 * Build: sh semtest.sh codeprobe; run in the Apple jail.
 */
#include <ctype.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define	STRIP(p)	((uintptr_t)(p) & 0x00007fffffffffffUL)

static void
name(uintptr_t a)
{
	Dl_info di;
	const char *s = (const char *)a;
	int i, ok = 1;

	printf("%#lx ", (unsigned long)a);
	if (a < 0x100000000UL)		/* no pointer */
		return;
	if (dladdr((void *)a, &di) != 0 && di.dli_sname != NULL &&
	    (uintptr_t)di.dli_saddr == a) {
		printf("%s", di.dli_sname);
		return;
	}
	for (i = 0; i < 4; i++)
		if (!isprint((unsigned char)s[i]))
			ok = 0;
	if (ok) {
		printf("\"%.80s\"", s);
		return;
	}
	if (dladdr((void *)a, &di) != 0)
		printf("%s+%#lx (%s)", di.dli_sname ? di.dli_sname : "?",
		    (unsigned long)(a - (uintptr_t)(di.dli_sname ?
		    di.dli_saddr : di.dli_fbase)), strrchr(di.dli_fname, '/') ?
		    strrchr(di.dli_fname, '/') + 1 : di.dli_fname);
	else
		printf("%#lx", (unsigned long)a);
}

/* adrp/ldr/br(aa) x16 or x17: the pointer the stub loads. */
static uintptr_t
stub(uintptr_t a)
{
	const uint32_t *w = (const uint32_t *)a;
	uintptr_t page;

	if ((w[0] & 0x9f00001f) != 0x90000011 &&
	    (w[0] & 0x9f00001f) != 0x90000010)
		return (0);
	page = (a & ~0xfffUL) + ((((int64_t)(((w[0] >> 5) & 0x7ffff) << 2 |
	    ((w[0] >> 29) & 3))) << 43) >> 31);
	if ((w[1] & 0xffc00000) == 0xf9400000)
		return (STRIP(*(uintptr_t *)(page +
		    ((w[1] >> 10) & 0xfff) * 8)));
	if ((w[1] & 0xff000000) == 0x91000000)	/* add x17, x17, #: auth stub */
		return (STRIP(*(uintptr_t *)(page + ((w[1] >> 10) & 0xfff))));
	return (0);
}

int
main(int argc, char **argv)
{
	void *h;
	uintptr_t f, t, page[32];
	const uint32_t *w;
	int n, i, r;

	if (argc < 3)
		return (1);
	setvbuf(stdout, NULL, _IONBF, 0);
	h = dlopen(argv[1], RTLD_NOW);
	if (h == NULL) {
		printf("dlopen: %s\n", dlerror());
		return (1);
	}
	if (argv[2][0] == '-' && argv[2][1] == '[') {	/* -[CLASS METHOD] */
		void *(*cls)(const char *) = dlsym(RTLD_DEFAULT,
		    "objc_getClass");
		void *(*sel)(const char *) = dlsym(RTLD_DEFAULT,
		    "sel_registerName");
		void *(*imp)(void *, void *) = dlsym(RTLD_DEFAULT,
		    "class_getMethodImplementation");
		char *c = argv[2] + 2, *s = strchr(c, ' ');

		if (cls == NULL || s == NULL || (*s++ = '\0',
		    s[strlen(s) - 1] = '\0', cls(c)) == NULL) {
			printf("no class\n");
			return (1);
		}
		f = STRIP(imp(cls(c), sel(s)));
	} else
		f = strncmp(argv[2], "0x", 2) == 0 ?
	    (uintptr_t)strtoull(argv[2], NULL, 16) : STRIP(dlsym(h, argv[2]));
	if (f == 0) {
		printf("no %s\n", argv[2]);
		return (1);
	}
	n = (argc > 3 ? atoi(argv[3]) : 512) / 4;
	w = (const uint32_t *)f;
	printf("at %#lx\n", (unsigned long)f);
	for (i = 0; i < n; i++)
		printf("%08x%c", w[i], i % 8 == 7 ? '\n' : ' ');
	printf("\n");
	memset(page, 0, sizeof(page));
	for (i = 0; i < n; i++) {
		uintptr_t pc = f + i * 4;

		if ((w[i] & 0xfc000000) == 0x94000000 ||
		    (w[i] & 0xfc000000) == 0x14000000) {
			t = pc + (((int64_t)(w[i] & 0x3ffffff) << 38) >> 36);
			printf("+%#x %s ", i * 4, (w[i] >> 31) ? "bl" : "b");
			if (stub(t) != 0) {
				printf("stub -> ");
				name(stub(t));
			} else
				name(t);
			printf("\n");
		} else if ((w[i] & 0x9f000000) == 0x90000000) {
			r = w[i] & 0x1f;
			page[r] = (pc & ~0xfffUL) + ((((int64_t)(((w[i] >> 5) &
			    0x7ffff) << 2 | ((w[i] >> 29) & 3))) << 43) >> 31);
		} else if ((w[i] & 0xff800000) == 0x91000000 &&
		    page[(w[i] >> 5) & 0x1f] != 0) {
			t = page[(w[i] >> 5) & 0x1f] + ((w[i] >> 10) & 0xfff);
			printf("+%#x adr ", i * 4);
			name(t);
			printf("\n");
			page[(w[i] >> 5) & 0x1f] = 0;
		} else if ((w[i] & 0xffc00000) == 0xf9400000 &&
		    page[(w[i] >> 5) & 0x1f] != 0) {
			t = page[(w[i] >> 5) & 0x1f] + ((w[i] >> 10) & 0xfff) * 8;
			printf("+%#x ldr [", i * 4);
			name(t);
			printf("] = ");
			name(STRIP(*(uintptr_t *)t));
			printf("\n");
			page[(w[i] >> 5) & 0x1f] = 0;
		}
	}
	return (0);
}
