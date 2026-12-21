/*
 * cachedump BASE ADDR LEN FILE: LEN bytes of the shared cache at ADDR, an
 * address in a process that had the cache at BASE ("shared region at" in
 * the kernel's log), written raw to FILE.  The bytes are read from this
 * process's own mapping of the cache, so no image is loaded and no
 * initializer runs (libimage4's panics in cryptexd).  Disassemble with
 * llvm-mc.  Build: sh semtest.sh cachedump; run in the Apple jail.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

const void *_dyld_get_shared_cache_range(size_t *length);

int
main(int argc, char **argv)
{
	uintptr_t base, addr, mine;
	size_t len, n;
	FILE *f;

	if (argc != 5) {
		fprintf(stderr, "usage: cachedump BASE ADDR LEN FILE\n");
		return (2);
	}
	base = (uintptr_t)strtoull(argv[1], NULL, 16);
	addr = (uintptr_t)strtoull(argv[2], NULL, 16);
	n = (size_t)strtoull(argv[3], NULL, 0);
	mine = (uintptr_t)_dyld_get_shared_cache_range(&len);
	if (addr < base || addr - base + n > len) {
		fprintf(stderr, "%#lx+%zu is not in the cache\n",
		    (unsigned long)addr, n);
		return (1);
	}
	if ((f = fopen(argv[4], "wb")) == NULL ||
	    fwrite((const void *)(addr - base + mine), 1, n, f) != n) {
		perror(argv[4]);
		return (1);
	}
	fclose(f);
	printf("%zu bytes at %#lx (here %#lx)\n", n, (unsigned long)addr,
	    (unsigned long)(addr - base + mine));
	return (0);
}
