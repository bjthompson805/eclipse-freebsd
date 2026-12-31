/*
 * vmcopytest: copies that share their pages copy-on-write (mach_vm_copy()
 * and MAP_MEM_VM_COPY entries of memory that can't be written in place),
 * the way LaunchServices passes its database around: lsd's read-only store
 * as a memory entry, mapped, and copied with vm_copy into new memory.  Each
 * side is written afterwards and must not show in the others.  The sharing
 * itself is seen by time and, on the host, by memory: "vmcopytest hold N"
 * keeps N copies of 10 MB for 20 s.
 * Build: sh semtest.sh vmcopytest; run in the Apple jail.
 */
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define	SIZE	(10 * 1024 * 1024)
#define	RW	(VM_PROT_READ | VM_PROT_WRITE)

static int passed, failed;

static void
expect(int ok, const char *what)
{
	printf("%s: %s\n", ok ? "ok" : "FAIL", what);
	if (ok)
		passed++;
	else
		failed++;
}

static char *
alloc(size_t size)
{
	mach_vm_address_t a = 0;

	if (mach_vm_allocate(mach_task_self(), &a, size,
	    VM_FLAGS_ANYWHERE) != KERN_SUCCESS) {
		printf("no memory\n");
		exit(1);
	}
	return ((char *)a);
}

static void
fill(char *p, size_t size, unsigned seed)
{
	size_t i;

	for (i = 0; i < size / 4; i++)
		((unsigned *)p)[i] = (unsigned)i * 2654435761u + seed;
}

/* every word is fill()'s, except the page at skip (-1: none) */
static int
is(const char *p, size_t size, unsigned seed, long skip)
{
	size_t i;

	for (i = 0; i < size / 4; i++) {
		if (skip >= 0 && i * 4 / 16384 == (size_t)skip)
			continue;
		if (((const unsigned *)p)[i] != (unsigned)i * 2654435761u +
		    seed)
			return (0);
	}
	return (1);
}

static int
protect(char *p, size_t size, int prot)
{

	return (mach_vm_protect(mach_task_self(), (mach_vm_address_t)p, size,
	    0, prot) == KERN_SUCCESS);
}

static int
copy(const char *src, size_t size, char *dst)
{

	return (mach_vm_copy(mach_task_self(), (mach_vm_address_t)src, size,
	    (mach_vm_address_t)dst) == KERN_SUCCESS);
}

static void
freemem(char *p, size_t size)
{

	mach_vm_deallocate(mach_task_self(), (mach_vm_address_t)p, size);
}

static double
ms(uint64_t t)
{
	static mach_timebase_info_data_t tb;

	if (tb.denom == 0)
		mach_timebase_info(&tb);
	return ((double)t * tb.numer / tb.denom / 1e6);
}

static mach_port_t
entry_of(char *p, size_t size)
{
	memory_object_size_t n = size;
	mach_port_t e = MACH_PORT_NULL;

	if (mach_make_memory_entry_64(mach_task_self(), &n,
	    (memory_object_offset_t)p, VM_PROT_READ | 0x200000, &e,
	    MACH_PORT_NULL) != KERN_SUCCESS || n != size)
		return (MACH_PORT_NULL);
	return (e);
}

static char *
map_entry(mach_port_t e, size_t size, int copyflag, int prot)
{
	mach_vm_address_t a = 0;

	/* 0x40: VM_PROT_IS_MASK, as libxpc asks */
	if (mach_vm_map(mach_task_self(), &a, size, 0, VM_FLAGS_ANYWHERE, e, 0,
	    copyflag, prot, VM_PROT_ALL | 0x40, VM_INHERIT_DEFAULT) !=
	    KERN_SUCCESS)
		return (NULL);
	return ((char *)a);
}

static void *
racer(void *arg)
{
	char *src = arg, *d;
	long i, bad = 0;

	for (i = 0; i < 300; i++) {
		d = alloc(1024 * 1024);
		if (!copy(src, 1024 * 1024, d))
			bad++;
		d[(i * 4096) % (1024 * 1024)] ^= 0x55;
		d[(i * 4096) % (1024 * 1024)] ^= 0x55;
		if (!is(d, 1024 * 1024, 7, -1))
			bad++;
		freemem(d, 1024 * 1024);
	}
	return ((void *)bad);
}

int
main(int argc, char **argv)
{
	char *s, *d, *d2, *m, *m2, *big;
	mach_port_t e;
	pthread_t t[4];
	uint64_t t0, tcow, tbytes;
	void *r;
	long bad = 0;
	int i, st;

	setvbuf(stdout, NULL, _IONBF, 0);
	s = alloc(SIZE);
	fill(s, SIZE, 1);

	if (argc > 2 && strcmp(argv[1], "hold") == 0) {
		protect(s, SIZE, VM_PROT_READ);
		e = entry_of(s, SIZE);
		for (i = 0; i < atoi(argv[2]); i++) {
			m = map_entry(e, SIZE, 1, RW | 0x40);
			d = alloc(SIZE);
			if (m == NULL || !copy(m, SIZE, d) ||
			    !is(d, SIZE, 1, -1))
				bad++;
			freemem(m, SIZE);
		}
		printf("holding %d copies, %ld bad\n", i, bad);
		sleep(20);
		return (bad != 0);
	}

	/* writable source: the bytes */
	d = alloc(SIZE);
	t0 = mach_absolute_time();
	expect(copy(s, SIZE, d), "copy of writable memory");
	tbytes = mach_absolute_time() - t0;
	s[5] ^= 1;
	expect(is(d, SIZE, 1, -1), "a write to the source isn't in it");
	s[5] ^= 1;
	freemem(d, SIZE);

	/* read-only source */
	expect(protect(s, SIZE, VM_PROT_READ), "make the source read-only");
	d = alloc(SIZE);
	d2 = alloc(SIZE);
	t0 = mach_absolute_time();
	expect(copy(s, SIZE, d), "copy of read-only memory");
	tcow = mach_absolute_time() - t0;
	expect(copy(s, SIZE, d2), "a second copy");
	printf("bytes %.3f ms, read-only %.3f ms\n", ms(tbytes), ms(tcow));
	expect(tcow * 4 < tbytes, "it's shared (4 times faster at least)");
	expect(is(d, SIZE, 1, -1) && is(d2, SIZE, 1, -1), "both have the data");
	memset(d + 3 * 16384, 'x', 16384);
	expect(is(d, SIZE, 1, 3) && d[3 * 16384] == 'x', "write to a copy");
	expect(is(s, SIZE, 1, -1) && is(d2, SIZE, 1, -1),
	    "the source and the other copy don't have it");
	expect(protect(s, SIZE, RW), "make the source writable");
	fill(s, SIZE, 2);
	expect(is(s, SIZE, 2, -1), "write all of the source");
	expect(is(d, SIZE, 1, 3) && is(d2, SIZE, 1, -1),
	    "the copies don't have it");
	expect(copy(s, SIZE, d2) && is(d2, SIZE, 2, -1),
	    "copy over a copy in use");
	freemem(d, SIZE);
	freemem(d2, SIZE);

	/* a part of a bigger allocation, with writable neighbours */
	big = alloc(4 * 1024 * 1024);
	fill(big, 4 * 1024 * 1024, 3);
	protect(big + 1024 * 1024, 1024 * 1024, VM_PROT_READ);
	d = alloc(1024 * 1024);
	expect(copy(big + 1024 * 1024, 1024 * 1024, d) &&
	    memcmp(d, big + 1024 * 1024, 1024 * 1024) == 0,
	    "copy of a read-only part");
	memset(big, 'n', 1024 * 1024);
	memset(big + 2 * 1024 * 1024, 'n', 1024 * 1024);
	protect(big + 1024 * 1024, 1024 * 1024, RW);
	memset(big + 1024 * 1024, 'm', 1024 * 1024);
	expect(((unsigned *)d)[0] == 262144u * 2654435761u + 3 &&
	    ((unsigned *)d)[262143] == 524287u * 2654435761u + 3,
	    "writes around and in the part aren't in the copy");
	expect(big[0] == 'n' && big[1024 * 1024] == 'm' &&
	    big[2 * 1024 * 1024] == 'n' && ((unsigned *)big)[786432] ==
	    786432u * 2654435761u + 3, "the allocation has them");
	freemem(d, 1024 * 1024);
	freemem(big, 4 * 1024 * 1024);

	/* a destination that isn't new, and one that overlaps */
	protect(s, SIZE, VM_PROT_READ);
	d = alloc(SIZE);
	memset(d, 'z', SIZE);
	expect(copy(s, SIZE, d) && is(d, SIZE, 2, -1),
	    "copy into memory in use");
	freemem(d, SIZE);
	d = alloc(SIZE);
	expect(copy(s + 100, SIZE - 200, d + 50) &&
	    memcmp(s + 100, d + 50, SIZE - 200) == 0 && d[0] == 0 &&
	    d[SIZE - 100] == 0, "copy at other alignments");
	freemem(d, SIZE);
	expect(mach_vm_copy(mach_task_self(), (mach_vm_address_t)s, SIZE,
	    (mach_vm_address_t)s) != KERN_SUCCESS, "no copy onto read-only");

	/* the entry, as XPC sends it */
	e = entry_of(s, SIZE);
	expect(e != MACH_PORT_NULL, "a copy entry of read-only memory");
	m = map_entry(e, SIZE, 1, RW | 0x40);
	m2 = map_entry(e, SIZE, 0, VM_PROT_READ);
	expect(m != NULL && m2 != NULL && is(m, SIZE, 2, -1) &&
	    is(m2, SIZE, 2, -1), "mapped twice");
	d = alloc(SIZE);
	expect(copy(m, SIZE, d), "vm_copy from the mapping");
	protect(s, SIZE, RW);
	fill(s, SIZE, 4);
	expect(is(m, SIZE, 2, -1) && is(m2, SIZE, 2, -1) &&
	    is(d, SIZE, 2, -1), "the source written: not in any of them");
	freemem(m, SIZE);
	freemem(m2, SIZE);
	mach_port_deallocate(mach_task_self(), e);
	expect(is(d, SIZE, 2, -1), "the copy outlives mapping and entry");
	fill(d, SIZE, 5);
	expect(is(d, SIZE, 5, -1) && is(s, SIZE, 4, -1), "and can be written");

	/* fork: the copy is the child's own */
	protect(s, SIZE, VM_PROT_READ);
	d2 = alloc(SIZE);
	copy(s, SIZE, d2);
	if (fork() == 0) {
		fill(d2, SIZE, 6);
		_exit(is(d2, SIZE, 6, -1) && is(s, SIZE, 4, -1) ? 0 : 1);
	}
	wait(&st);
	expect(st == 0 && is(d2, SIZE, 4, -1), "a child's writes stay there");
	freemem(d2, SIZE);
	freemem(d, SIZE);
	freemem(s, SIZE);

	/* four threads copying the same source */
	s = alloc(1024 * 1024);
	fill(s, 1024 * 1024, 7);
	protect(s, 1024 * 1024, VM_PROT_READ);
	for (i = 0; i < 4; i++)
		pthread_create(&t[i], NULL, racer, s);
	for (i = 0; i < 4; i++) {
		pthread_join(t[i], &r);
		bad += (long)r;
	}
	expect(bad == 0 && is(s, 1024 * 1024, 7, -1),
	    "4 threads, 300 copies each");

	printf("%d passed, %d failed\n", passed, failed);
	return (failed != 0);
}
