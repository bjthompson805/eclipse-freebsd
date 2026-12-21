/*
 * espprobe [ENGINE...]: espresso_create_context(engine, -1) for each
 * engine (default: 0 CPU, 5 MPS, 10007 ANE), and whether it made one.
 * replayd's Portrait logs "Error creating espresso context" and then
 * aborts in a fallback; this shows which of Espresso's backends fail
 * here.
 *
 * espprobe -c IMAGE [FILE]: the calls to espresso_create_context in IMAGE
 * (a framework binary, loaded here): each call's address, and with FILE
 * the 256 bytes of code before the last one written there raw (for
 * llvm-mc), to see how the caller picks the engine.
 *
 * Build: sh semtest.sh espprobe; run in the Apple jail.
 */
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <mach-o/loader.h>
#include <objc/runtime.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define	ESPRESSO	"/System/Library/PrivateFrameworks/Espresso.framework/Espresso"

static void *
strip(void *p)
{

	/* arm64e: drop the pointer's signature (bits above the VA) */
	return ((void *)((uintptr_t)p & 0x0000007fffffffffULL));
}

static int
calls(const char *image, const char *file)
{
	const struct mach_header_64 *mh;
	const uint32_t *text;
	unsigned long size;
	uintptr_t target, pc, last = 0;
	void *h, *create;
	unsigned long i;
	FILE *f;

	if (dlopen(ESPRESSO, RTLD_NOW) == NULL ||
	    (h = dlopen(image, RTLD_NOW)) == NULL) {
		printf("dlopen: %s\n", dlerror());
		return (1);
	}
	create = dlsym(RTLD_DEFAULT, "espresso_create_context");
	if (create == NULL) {
		printf("no espresso_create_context\n");
		return (1);
	}
	target = (uintptr_t)strip(create);
	(void)h;
	mh = NULL;
	for (i = 0; i < _dyld_image_count(); i++)
		if (strcmp(_dyld_get_image_name((uint32_t)i), image) == 0) {
			mh = (const struct mach_header_64 *)
			    _dyld_get_image_header((uint32_t)i);
			break;
		}
	if (mh == NULL) {
		printf("%s: no header\n", image);
		return (1);
	}
	text = (const uint32_t *)getsectiondata(mh, "__TEXT", "__text", &size);
	printf("%s at %p, __text %p+%#lx; espresso_create_context %#lx\n",
	    image, (void *)mh, (void *)text, size, (unsigned long)target);
	for (i = 0; i < size / 4; i++) {
		if ((text[i] & 0xfc000000) != 0x94000000)
			continue;
		pc = (uintptr_t)&text[i];
		if (pc + (uintptr_t)((int64_t)((int32_t)(text[i] << 6) >> 6) *
		    4) == target) {
			printf("bl at %#lx\n", (unsigned long)pc);
			last = pc;
		}
	}
	if (file != NULL && last != 0) {
		if ((f = fopen(file, "wb")) == NULL ||
		    fwrite((const void *)(last - 256), 1, 260, f) != 260) {
			perror(file);
			return (1);
		}
		fclose(f);
		printf("wrote %#lx..%#lx to %s\n", (unsigned long)(last - 256),
		    (unsigned long)(last + 4), file);
	}
	return (0);
}

/* -m IMAGE WORD...: IMAGE's ObjC methods whose names contain a WORD */
static int
methods(const char *image, int nw, char **words)
{
	const char **names;
	unsigned int nc, nm, i, j;
	Method *ml;
	Class c;
	const char *sel;
	int pass, w;

	if (dlopen(ESPRESSO, RTLD_NOW) == NULL ||
	    dlopen(image, RTLD_NOW) == NULL) {
		printf("dlopen: %s\n", dlerror());
		return (1);
	}
	names = objc_copyClassNamesForImage(image, &nc);
	for (i = 0; i < nc; i++) {
		c = objc_getClass(names[i]);
		for (pass = 0; pass < 2; pass++) {
			ml = class_copyMethodList(pass ? object_getClass((id)c) :
			    c, &nm);
			for (j = 0; j < nm; j++) {
				sel = sel_getName(method_getName(ml[j]));
				for (w = 0; w < nw; w++)
					if (strcasestr(sel, words[w]) != NULL ||
					    strcasestr(names[i], words[w]) != NULL)
						break;
				if (w < nw) {
					void *imp = strip((void *)
					    method_getImplementation(ml[j]));
					Dl_info di;

					if (dladdr(imp, &di) == 0)
						di.dli_fname = "?", di.dli_fbase = 0;
					printf("%c[%s %s] %p (%s+%#lx)\n",
					    pass ? '+' : '-', names[i], sel, imp,
					    di.dli_fname, (unsigned long)
					    ((char *)imp - (char *)di.dli_fbase));
				}
			}
			free(ml);
		}
	}
	return (0);
}

int
main(int argc, char **argv)
{
	static const int defaults[] = { 0, 5, 10007 };
	void *(*create)(int, int);
	void (*destroy)(void *);
	void *h, *ctx;
	int i, n, engine;

	if (argc > 2 && strcmp(argv[1], "-c") == 0)
		return (calls(argv[2], argc > 3 ? argv[3] : NULL));
	if (argc > 3 && strcmp(argv[1], "-m") == 0)
		return (methods(argv[2], argc - 3, argv + 3));
	if ((h = dlopen(ESPRESSO, RTLD_NOW)) == NULL) {
		printf("dlopen: %s\n", dlerror());
		return (1);
	}
	create = (void *(*)(int, int))dlsym(h, "espresso_create_context");
	destroy = (void (*)(void *))dlsym(h, "espresso_context_destroy");
	if (create == NULL) {
		printf("no espresso_create_context\n");
		return (1);
	}
	n = argc > 1 ? argc - 1 : (int)(sizeof(defaults) / sizeof(defaults[0]));
	for (i = 0; i < n; i++) {
		engine = argc > 1 ? atoi(argv[i + 1]) : defaults[i];
		ctx = create(engine, -1);
		printf("engine %d: %s\n", engine, ctx != NULL ? "made" : "NULL");
		fflush(stdout);
		if (ctx != NULL && destroy != NULL)
			destroy(ctx);
	}
	return (0);
}
