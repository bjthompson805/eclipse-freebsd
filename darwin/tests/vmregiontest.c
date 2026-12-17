/*
 * vmregiontest: the region queries describe this task's own memory.
 * mach_vm_region and vm_region_64 (basic info) and mach_vm_region_recurse
 * (the full and the short form) of a new three-page mapping whose middle
 * page was made read-only: the entry found, its protections, the next entry
 * found from a hole, and failure past the last entry. CoreAnimation asks
 * this of every piece of memory it sends to the window server by reference
 * and sends nothing when the query fails ("failed to query region").
 *
 * Build: clang19 -target arm64-apple-macos11 -isysroot $DARLING_SDK -O1 -c
 * vmregiontest.c; ld64.lld19 -arch arm64 -platform_version macos 11.0 11.0
 * -syslibroot $DARLING_ROOT -o vmregiontest vmregiontest.o -lSystem
 */
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <stdio.h>
#include <string.h>

static int bad;

static void
check(const char *what, int ok)
{
	printf("%s: %s\n", what, ok ? "ok" : "FAILED");
	bad += !ok;
}

int
main(void)
{
	mach_port_t task = mach_task_self(), name;
	mach_vm_address_t base = 0, a;
	mach_vm_size_t pg = vm_page_size, sz;
	vm_region_basic_info_data_64_t b;
	vm_region_submap_info_data_64_t s;
	vm_region_submap_short_info_data_64_t sh;
	mach_msg_type_number_t cnt;
	natural_t depth;
	kern_return_t kr;
	vm_address_t a32;
	vm_size_t sz32;

	kr = mach_vm_allocate(task, &base, 3 * pg, VM_FLAGS_ANYWHERE);
	check("allocate", kr == KERN_SUCCESS);
	memset((void *)base, 1, 3 * pg);
	kr = mach_vm_protect(task, base + pg, pg, FALSE, VM_PROT_READ);
	check("protect", kr == KERN_SUCCESS);

	/* the middle page, asked for from inside it */
	a = base + pg + 100; sz = 0; cnt = VM_REGION_BASIC_INFO_COUNT_64;
	memset(&b, 0xff, sizeof(b));
	kr = mach_vm_region(task, &a, &sz, VM_REGION_BASIC_INFO_64,
	    (vm_region_info_t)&b, &cnt, &name);
	printf("middle: kr %#x at %#llx size %#llx prot %d max %d cnt %u\n",
	    kr, a, sz, b.protection, b.max_protection, cnt);
	check("mach_vm_region middle", kr == KERN_SUCCESS && a == base + pg &&
	    sz == pg && b.protection == VM_PROT_READ &&
	    (b.max_protection & VM_PROT_WRITE) != 0 &&
	    cnt == VM_REGION_BASIC_INFO_COUNT_64);

	/* the last page, writable; vm_region_64 */
	a32 = base + 2 * pg; sz32 = 0; cnt = VM_REGION_BASIC_INFO_COUNT_64;
	kr = vm_region_64(task, &a32, &sz32, VM_REGION_BASIC_INFO_64,
	    (vm_region_info_t)&b, &cnt, &name);
	check("vm_region_64 last", kr == KERN_SUCCESS &&
	    a32 == base + 2 * pg && sz32 >= pg &&
	    b.protection == (VM_PROT_READ | VM_PROT_WRITE));

	/* a count too small for the flavor, and an unknown flavor */
	a = base; cnt = VM_REGION_BASIC_INFO_COUNT_64 - 1;
	kr = mach_vm_region(task, &a, &sz, VM_REGION_BASIC_INFO_64,
	    (vm_region_info_t)&b, &cnt, &name);
	check("short count", kr == KERN_INVALID_ARGUMENT);
	a = base; cnt = VM_REGION_BASIC_INFO_COUNT_64;
	kr = mach_vm_region(task, &a, &sz, 77, (vm_region_info_t)&b, &cnt,
	    &name);
	check("unknown flavor", kr == KERN_INVALID_ARGUMENT);

	/* from a hole: the next entry above it */
	kr = mach_vm_deallocate(task, base + pg, pg);
	check("deallocate middle", kr == KERN_SUCCESS);
	a = base + pg; sz = 0; cnt = VM_REGION_BASIC_INFO_COUNT_64;
	kr = mach_vm_region(task, &a, &sz, VM_REGION_BASIC_INFO_64,
	    (vm_region_info_t)&b, &cnt, &name);
	check("from a hole", kr == KERN_SUCCESS && a == base + 2 * pg);

	/* the full form */
	a = base; sz = 0; depth = 5; cnt = VM_REGION_SUBMAP_INFO_COUNT_64;
	memset(&s, 0xff, sizeof(s));
	kr = mach_vm_region_recurse(task, &a, &sz, &depth,
	    (vm_region_recurse_info_t)&s, &cnt);
	printf("recurse: kr %#x at %#llx size %#llx depth %u prot %d "
	    "resident %u refs %u mode %u cnt %u\n", kr, a, sz, depth,
	    s.protection, s.pages_resident, s.ref_count, s.share_mode, cnt);
	check("recurse", kr == KERN_SUCCESS && a == base && sz == pg &&
	    depth == 0 && s.is_submap == 0 &&
	    s.protection == (VM_PROT_READ | VM_PROT_WRITE) &&
	    s.pages_resident == 1 && s.share_mode == SM_PRIVATE &&
	    cnt == VM_REGION_SUBMAP_INFO_COUNT_64);

	/* the short form */
	a = base; sz = 0; depth = 0;
	cnt = VM_REGION_SUBMAP_SHORT_INFO_COUNT_64;
	memset(&sh, 0xff, sizeof(sh));
	kr = mach_vm_region_recurse(task, &a, &sz, &depth,
	    (vm_region_recurse_info_t)&sh, &cnt);
	check("recurse short", kr == KERN_SUCCESS && a == base && sz == pg &&
	    sh.protection == (VM_PROT_READ | VM_PROT_WRITE) &&
	    sh.is_submap == 0 && cnt == VM_REGION_SUBMAP_SHORT_INFO_COUNT_64);

	/* a walk of the whole map ends, on KERN_INVALID_ADDRESS */
	{
		unsigned n = 0;

		for (a = 0; n < 100000; a += sz, n++) {
			cnt = VM_REGION_BASIC_INFO_COUNT_64;
			kr = mach_vm_region(task, &a, &sz,
			    VM_REGION_BASIC_INFO_64, (vm_region_info_t)&b,
			    &cnt, &name);
			if (kr != KERN_SUCCESS)
				break;
		}
		printf("walk: %u regions, then kr %#x\n", n, kr);
		check("walk", n > 3 && n < 100000 &&
		    kr == KERN_INVALID_ADDRESS);
	}
	return (bad != 0);
}
