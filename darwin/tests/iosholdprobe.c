/*
 * How darwin.ko counts a process's hold on an IOSurface, against what
 * IOSurface.framework expects: one client object a process, made from the
 * kernel's reply when the process has none; when the object goes, trap 4
 * and then, out of the framework's lock, trap 5.
 *
 *   ports: the surface is looked up from its port N times, all are
 *     released, then it is looked up by ID.  WindowServer crashed on such a
 *     surface in IOSurfaceClientGetIndexedTimestamp: no timestamps' address
 *     in the reply.
 *   race: threads look the surface up by ID, read it and release it.
 *
 * Another process holds the surface meanwhile, so that it doesn't go.  Each
 * case runs in a child: a crash is a failure.  Exits 0 if all pass.
 *
 * Build: sh darwin/tests/semtest.sh iosholdprobe; run it in the Apple jail.
 */
#include <dlfcn.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define	THREADS		4
#define	RACE_SECONDS	3
#define	MAGIC		0x5a17c0deu

extern char **environ;

static void *(*s_create)(const void *);
static void *(*s_lookup)(uint32_t);
static uint32_t (*s_id)(void *);
static uint32_t (*s_mkport)(void *);
static void *(*s_fromport)(uint32_t);
static void *(*s_base)(void *);
static size_t (*s_size)(void *);
static uint32_t (*s_seed)(void *);
static void (*cf_release)(const void *);
static void *(*cf_dict)(const void *, long, const void *, const void *);
static void (*cf_set)(void *, const void *, const void *);
static const void *(*cf_num)(const void *, long, const void *);

static void
load(void)
{
	void *s = dlopen("/System/Library/Frameworks/IOSurface.framework/IOSurface",
	    RTLD_NOW);
	void *c = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation",
	    RTLD_NOW);

	if (s == NULL || c == NULL) {
		printf("dlopen: %s\n", dlerror());
		exit(2);
	}
#define	SYM(p, h, n) do {						\
	if ((*(void **)&(p) = dlsym(h, n)) == NULL) {			\
		printf("no %s\n", n);					\
		exit(2);						\
	}								\
} while (0)
	SYM(s_create, s, "IOSurfaceCreate");
	SYM(s_lookup, s, "IOSurfaceLookup");
	SYM(s_id, s, "IOSurfaceGetID");
	SYM(s_mkport, s, "IOSurfaceCreateMachPort");
	SYM(s_fromport, s, "IOSurfaceLookupFromMachPort");
	SYM(s_base, s, "IOSurfaceGetBaseAddress");
	SYM(s_size, s, "IOSurfaceGetAllocSize");
	SYM(s_seed, s, "IOSurfaceGetSeed");
	SYM(cf_release, c, "CFRelease");
	SYM(cf_dict, c, "CFDictionaryCreateMutable");
	SYM(cf_set, c, "CFDictionarySetValue");
	SYM(cf_num, c, "CFNumberCreate");
}

/* A 64 x 64 surface any process can look up, with MAGIC in it. */
static void *
make(void)
{
	void *cf = dlopen(NULL, RTLD_NOW), *ios = cf, *d, *s;
	static const char *keys[] = { "kIOSurfaceWidth", "kIOSurfaceHeight",
	    "kIOSurfaceBytesPerElement" };
	int vals[] = { 64, 64, 4 };
	void **k;
	const void **yes;
	int i;

	d = cf_dict(NULL, 0, dlsym(cf, "kCFTypeDictionaryKeyCallBacks"),
	    dlsym(cf, "kCFTypeDictionaryValueCallBacks"));
	for (i = 0; i < 3; i++) {
		if ((k = dlsym(ios, keys[i])) == NULL)
			exit(2);
		cf_set(d, *k, cf_num(NULL, 3 /* SInt32 */, &vals[i]));
	}
	k = dlsym(ios, "kIOSurfaceIsGlobal");
	yes = dlsym(cf, "kCFBooleanTrue");
	if (k == NULL || yes == NULL)
		exit(2);
	cf_set(d, *k, *yes);
	if ((s = s_create(d)) != NULL)
		*(volatile uint32_t *)s_base(s) = MAGIC;
	return (s);
}

/*
 * Is the surface whole: its pixels, and its state page?  The seed is read
 * through the reply's pointer to that page, which has the timestamps too;
 * without the pointer this is a SIGSEGV.
 */
static int
whole(void *s)
{

	(void)s_seed(s);
	if (s_base(s) == NULL || s_base(s) == (void *)-1)
		return (0);
	return (*(volatile uint32_t *)s_base(s) == MAGIC);
}

static int
ports(uint32_t id, int n)
{
	void *s, *l[64];
	uint32_t port;
	int i;

	if ((s = s_lookup(id)) == NULL)
		return (printf("  the first lookup failed\n"), 1);
	port = s_mkport(s);
	for (i = 0; i < n; i++)
		if ((l[i] = s_fromport(port)) == NULL)
			return (printf("  lookup %d from the port failed\n",
			    i), 1);
	for (i = 0; i < n; i++)
		cf_release(l[i]);
	cf_release(s);
	/* the process has no client object now */
	if ((s = s_fromport(port)) == NULL)
		return (printf("  lost: no surface from the port\n"), 1);
	cf_release(s);
	if ((s = s_lookup(id)) == NULL)
		return (printf("  lost: no surface by ID\n"), 1);
	if (!whole(s))
		return (printf("  base %p: not the surface\n", s_base(s)), 1);
	cf_release(s);
	return (0);
}

static uint32_t race_id;
static time_t race_end;
static int race_bad;
static long race_n;

static void *
racer(void *arg)
{
	void *s;

	(void)arg;
	while (time(NULL) < race_end) {
		if ((s = s_lookup(race_id)) == NULL || !whole(s)) {
			__sync_fetch_and_add(&race_bad, 1);
			break;
		}
		cf_release(s);
		__sync_fetch_and_add(&race_n, 1);
	}
	return (NULL);
}

static int
race(uint32_t id)
{
	pthread_t t[THREADS];
	int i;

	race_id = id;
	race_end = time(NULL) + RACE_SECONDS;
	for (i = 0; i < THREADS; i++)
		pthread_create(&t[i], NULL, racer, NULL);
	for (i = 0; i < THREADS; i++)
		pthread_join(t[i], NULL);
	printf("  %ld lookups, %d bad\n", race_n, race_bad);
	return (race_bad != 0);
}

int
main(int argc, char **argv)
{
	static const char *cases[] = { "0", "1", "2", "3", "8", "race" };
	char id[16];
	void *s;
	pid_t pid;
	int bad = 0, i, st;

	setvbuf(stdout, NULL, _IONBF, 0);
	load();
	if (argc == 3) {
		uint32_t n = strtoul(argv[2], NULL, 0);

		if (strcmp(argv[1], "race") == 0)
			return (race(n));
		return (ports(n, atoi(argv[1])));
	}
	if ((s = make()) == NULL)
		return (printf("no surface\n"), 2);
	snprintf(id, sizeof(id), "%u", s_id(s));
	for (i = 0; i < (int)(sizeof(cases) / sizeof(cases[0])); i++) {
		char *av[] = { argv[0], (char *)(uintptr_t)cases[i], id, NULL };

		if (posix_spawn(&pid, argv[0], NULL, NULL, av, environ) != 0 ||
		    waitpid(pid, &st, 0) != pid)
			return (printf("no child\n"), 2);
		printf("%-5s %s", cases[i], st == 0 ? "ok\n" : "FAILED");
		if (WIFSIGNALED(st))
			printf(": signal %d\n", WTERMSIG(st));
		else if (st != 0)
			printf("\n");
		bad |= st != 0;
	}
	return (bad);
}
