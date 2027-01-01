/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Takes FairPlayIOKit.kext, unchanged, out of a macOS kernel (a kernelcache,
 * decompressed: a Mach-O file set of the kernel and its drivers), for
 * darwin-fairplay-host to load.  Writes two files:
 *
 *	driver		the driver's segments, one after another
 *	driver.txt	what it takes to place them, a line each (in hex):
 *	  S addr size filesize offset name	a segment, and where in driver
 *	  R addr target auth div addrdiv key	a pointer into the driver
 *	  X addr name auth div addrdiv key	a pointer to the kernel's NAME
 *	  N addr name				one of the driver's symbols
 *	  V class slot div name			where the kernel's class has
 *						its virtual function NAME
 *
 * auth, div, addrdiv and key are how the pointer is signed (the chained
 * fixups' format 8, DYLD_CHAINED_PTR_64_KERNEL_CACHE).
 */
#include <sys/types.h>
#include <sys/mman.h>
#include <sys/stat.h>

#include <err.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "extract.h"

#define	KEXT		"com.apple.driver.FairPlayIOKit"
#define	KERNEL		"com.apple.kernel"

#define	MH_MAGIC_64	0xfeedfacf
#define	LC_SYMTAB	0x2
#define	LC_SEGMENT_64	0x19
#define	LC_FIXUPS	0x80000034	/* LC_DYLD_CHAINED_FIXUPS */
#define	LC_FILESET	0x80000035	/* LC_FILESET_ENTRY */
#define	PTR_KERNEL_CACHE 8

struct seg { uint64_t va, size, fsize, off; char name[17]; };
struct name { uint64_t va; int rank; const char *s; };

static const uint8_t *k;
static uint64_t ksize;
static struct seg segs[16], tops[64];
static int nsegs, ntops;
static struct name *names;
static size_t nnames, cap;

static const void *
at(uint64_t o, uint64_t n)
{

	if (o > ksize || n > ksize - o)
		errx(1, "the kernel file ends too early");
	return (k + o);
}

static uint16_t
u16(uint64_t o)
{
	uint16_t v;

	memcpy(&v, at(o, 2), 2);
	return (v);
}

static uint32_t
u32(uint64_t o)
{
	uint32_t v;

	memcpy(&v, at(o, 4), 4);
	return (v);
}

static uint64_t
u64(uint64_t o)
{
	uint64_t v;

	memcpy(&v, at(o, 8), 8);
	return (v);
}

static const char *
str(uint64_t o)
{
	const char *s = at(o, 1);

	if (memchr(s, '\0', ksize - o) == NULL)
		errx(1, "the kernel file ends in a name");
	return (s);
}

/* The load commands of the Mach-O header at o: *p, the next each time. */
static int
next_cmd(uint64_t o, uint32_t *i, uint64_t *p)
{

	if (*i == 0)
		*p = o + 32;
	else {
		if (u32(*p + 4) < 8)
			errx(1, "a load command of no size");
		*p += u32(*p + 4);
	}
	return ((*i)++ < u32(o + 16));
}

static void
get_seg(struct seg *s, uint64_t p)
{

	memcpy(s->name, at(p + 8, 16), 16);
	s->name[16] = '\0';
	s->va = u64(p + 24);
	s->size = u64(p + 32);
	s->off = u64(p + 40);
	s->fsize = u64(p + 48);
}

static int
inside(uint64_t a)
{

	for (int i = 0; i < nsegs; i++)
		if (a >= segs[i].va && a - segs[i].va < segs[i].size)
			return (1);
	return (0);
}

/* By address; of names for one, the kernel's last, or else the first. */
static int
by_va(const void *x, const void *y)
{
	const struct name *a = x, *b = y;

	if (a->va != b->va)
		return (a->va < b->va ? -1 : 1);
	return ((a->rank > b->rank) - (a->rank < b->rank));
}

static void
get_names(uint64_t p, int kernel)
{
	uint64_t e, so = u32(p + 8), st = u32(p + 16), va;
	static int rank;
	uint8_t type;

	for (uint32_t i = 0; i < u32(p + 12); i++) {
		e = so + 16 * (uint64_t)i;
		type = *(const uint8_t *)at(e + 4, 1);
		va = u64(e + 8);
		if (va == 0 || (type & 0xe0) != 0 || (type & 0xe) != 0xe)
			continue;
		if (nnames == cap) {
			cap = cap ? cap * 2 : 1 << 16;
			if ((names = realloc(names, cap * sizeof(*names))) ==
			    NULL)
				err(1, "realloc");
		}
		rank++;
		names[nnames++] = (struct name){ va, kernel ? -rank : rank,
		    str(st + u32(e)) };
	}
}

static const char *
name_of(uint64_t va)
{
	static char none[32];
	size_t lo = 0, hi = nnames;

	while (lo < hi) {
		size_t mid = (lo + hi) / 2;

		if (names[mid].va < va)
			lo = mid + 1;
		else
			hi = mid;
	}
	if (lo < nnames && names[lo].va == va)
		return (names[lo].s);
	snprintf(none, sizeof(none), "?%jx", (uintmax_t)va);
	return (none);
}

/* The chain of pointers that starts at a, of which the driver's go to t. */
static void
chain(FILE *t, uint64_t a, uint64_t base)
{
	struct seg *s;
	uint64_t to, w;
	uint32_t n;

	for (s = tops; s < tops + ntops; s++)
		if (a >= s->va && a - s->va < s->size)
			break;
	if (s == tops + ntops)
		errx(1, "pointers outside the kernel's segments");
	do {
		w = u64(a - s->va + s->off);
		if (inside(a)) {
			to = base + (w & 0x3fffffff);
			if (inside(to))
				fprintf(t, "R %jx %jx", (uintmax_t)a,
				    (uintmax_t)to);
			else
				fprintf(t, "X %jx %s", (uintmax_t)a,
				    name_of(to));
			fprintf(t, " %d %x %d %d\n", (int)(w >> 63),
			    (unsigned)(w >> 32 & 0xffff), (int)(w >> 48 & 1),
			    (int)(w >> 49 & 3));
		}
		n = w >> 51 & 0xfff;
		a += 4 * n;
	} while (n != 0);
}

static void
pointers(FILE *t, uint64_t fixups, uint64_t base)
{
	uint64_t a, b = fixups + u32(fixups + 4), segoff, x;
	uint32_t page;

	for (uint32_t i = 0; i < u32(b); i++) {
		if ((x = u32(b + 4 + 4 * (uint64_t)i)) == 0)
			continue;
		x += b;
		page = u16(x + 4);
		segoff = u64(x + 8);
		if (u16(x + 6) != PTR_KERNEL_CACHE)
			errx(1, "pointers of an unknown format, %u",
			    u16(x + 6));
		for (uint32_t n = 0; n < u16(x + 20); n++) {
			int wanted = 0;

			if (u16(x + 22 + 2 * n) == 0xffff)
				continue;
			a = base + segoff + (uint64_t)n * page;
			for (int j = 0; j < nsegs; j++)
				wanted |= segs[j].va < a + page &&
				    a < segs[j].va + segs[j].size;
			if (wanted)
				chain(t, a + u16(x + 22 + 2 * n), base);
		}
	}
}

/*
 * The table of virtual functions of one of the kernel's classes: the driver
 * calls the objects it is given by slot, and the slots are the kernel's to
 * move.  (The table ends where the next symbol is.)
 */
static void
class_table(FILE *t, const char *vt, uint64_t base)
{
	uint64_t a, end, w;
	const char *name;
	struct seg *s;
	size_t n;

	for (n = 0; n < nnames; n++)
		if (strcmp(names[n].s, vt) == 0)
			break;
	if (n == nnames)
		errx(1, "the kernel has no %s", vt);
	a = names[n].va;
	while (n < nnames && names[n].va == a)
		n++;
	for (s = tops; s < tops + ntops; s++)
		if (a >= s->va && a - s->va < s->size)
			break;
	if (s == tops + ntops)
		errx(1, "%s is outside the kernel's segments", vt);
	end = s->va + s->fsize;
	if (n < nnames && names[n].va < end)
		end = names[n].va;
	for (uint64_t slot = 16; a + slot + 8 <= end; slot += 8) {
		w = u64(a + slot - s->va + s->off);
		if ((w >> 63) == 0)
			continue;
		name = name_of(base + (w & 0x3fffffff));
		if (name[0] != '?')
			fprintf(t, "V %s %jx %x %s\n", vt,
			    (uintmax_t)(slot - 16),
			    (unsigned)(w >> 32 & 0xffff), name);
	}
}

void
extract_driver(const char *kernel, const char *dir)
{
	/* those whose objects darwin-fairplay-host makes (its objs[]) */
	static const char *const classes[] = { "__ZTV9OSBoolean",
	    "__ZTV11IOMemoryMap", "__ZTV18IOMemoryDescriptor",
	    "__ZTV25IOGeneralMemoryDescriptor",
	    "__ZTV24IOBufferMemoryDescriptor" };
	uint64_t base = ~0ULL, driver = 0, fixups = 0, off = 0, p, q;
	char data[1024], text[1024];
	uint32_t i, j;
	struct stat sb;
	FILE *d, *t;
	int fd;

	if ((fd = open(kernel, O_RDONLY)) < 0 || fstat(fd, &sb) != 0)
		err(1, "%s", kernel);
	ksize = sb.st_size;
	if (ksize == 0 || (k = mmap(NULL, ksize, PROT_READ, MAP_PRIVATE, fd,
	    0)) == MAP_FAILED)
		err(1, "%s", kernel);
	if (u32(0) != MH_MAGIC_64)
		errx(1, "%s is not a decompressed macOS kernel", kernel);

	for (i = 0; next_cmd(0, &i, &p);)
		if (u32(p) == LC_FILESET) {
			if (strcmp(str(p + u32(p + 24)), KEXT) == 0)
				driver = u64(p + 16);
		} else if (u32(p) == LC_FIXUPS)
			fixups = u32(p + 8);
		else if (u32(p) == LC_SEGMENT_64 && u64(p + 32) != 0) {
			if (ntops == 64)
				errx(1, "too many segments");
			get_seg(&tops[ntops], p);
			if (tops[ntops].va < base)
				base = tops[ntops].va;
			ntops++;
		}
	if (driver == 0 || fixups == 0)
		errx(1, "%s has no %s", kernel, KEXT);

	snprintf(data, sizeof(data), "%s/driver", dir);
	snprintf(text, sizeof(text), "%s/driver.txt", dir);
	if ((d = fopen(data, "w")) == NULL)
		err(1, "%s", data);
	if ((t = fopen(text, "w")) == NULL)
		err(1, "%s", text);
	for (j = 0; next_cmd(driver, &j, &q);) {
		if (u32(q) != LC_SEGMENT_64 || u64(q + 32) == 0)
			continue;
		if (nsegs == 16)
			errx(1, "too many segments in the driver");
		get_seg(&segs[nsegs], q);
		if (strcmp(segs[nsegs].name, "__LINKEDIT") == 0)
			continue;
		fprintf(t, "S %jx %jx %jx %jx %s\n",
		    (uintmax_t)segs[nsegs].va, (uintmax_t)segs[nsegs].size,
		    (uintmax_t)segs[nsegs].fsize, (uintmax_t)off,
		    segs[nsegs].name);
		fwrite(at(segs[nsegs].off, segs[nsegs].fsize), 1,
		    segs[nsegs].fsize, d);
		off += segs[nsegs].fsize;
		nsegs++;
	}
	for (i = 0; next_cmd(0, &i, &p);) {
		if (u32(p) != LC_FILESET)
			continue;
		for (j = 0; next_cmd(u64(p + 16), &j, &q);)
			if (u32(q) == LC_SYMTAB)
				get_names(q, strcmp(str(p + u32(p + 24)),
				    KERNEL) == 0);
	}
	qsort(names, nnames, sizeof(*names), by_va);
	pointers(t, fixups, base);
	/* (darwin-fairplay-host wants them in order) */
	for (size_t n = 0; n < nnames; n++)
		if (inside(names[n].va) &&
		    (n == 0 || names[n - 1].va != names[n].va))
			fprintf(t, "N %jx %s\n", (uintmax_t)names[n].va,
			    names[n].s);
	for (size_t n = 0; n < sizeof(classes) / sizeof(classes[0]); n++)
		class_table(t, classes[n], base);
	if (ferror(d) || fclose(d) != 0)
		err(1, "%s", data);
	if (ferror(t) || fclose(t) != 0)
		err(1, "%s", text);
}
