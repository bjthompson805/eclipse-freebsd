/*
 * vmreadtest: vm_read and mach_vm_read of this task's own memory give a
 * new mapping with the same bytes (sizes within a page, unaligned, large),
 * and an unmapped source fails. IOKit's HID event server serializes every
 * reply this way (_IOHIDSerialize), so its clients saw no services without
 * it.
 *
 * Build: clang19 -target arm64-apple-macos11 -isysroot $DARLING_SDK -O1 -c
 * vmreadtest.c; ld64.lld19 -arch arm64 -platform_version macos 11.0 11.0
 * -syslibroot $DARLING_ROOT -o vmreadtest vmreadtest.o -lSystem
 */
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int
one(size_t len, int wide)
{
	char *src = (char *)malloc(len + 16) + 5;	/* unaligned */
	vm_offset_t out = 0;
	mach_msg_type_number_t cnt = 0;
	kern_return_t kr;
	int ok;

	for (size_t i = 0; i < len; i++)
		src[i] = (char)(i * 31 + 7);
	if (wide)
		kr = mach_vm_read(mach_task_self(), (mach_vm_address_t)src, len,
		    &out, &cnt);
	else
		kr = vm_read(mach_task_self(), (vm_address_t)src, len, &out,
		    &cnt);
	ok = kr == KERN_SUCCESS && cnt == len && out != 0 &&
	    (void *)out != (void *)src && memcmp((void *)out, src, len) == 0;
	printf("%s %zu: kr %#x cnt %u at %#lx: %s\n", wide ? "mach_vm_read" :
	    "vm_read", len, kr, cnt, (unsigned long)out, ok ? "ok" : "FAILED");
	if (kr == KERN_SUCCESS && out != 0)
		vm_deallocate(mach_task_self(), out, cnt);
	free(src - 5);
	return (!ok);
}

int
main(void)
{
	static const size_t lens[] = { 1, 100, 16384, 16385, 100000, 4 << 20 };
	vm_offset_t out = 0;
	mach_msg_type_number_t cnt = 0;
	kern_return_t kr;
	int bad = 0;

	for (unsigned i = 0; i < sizeof(lens) / sizeof(lens[0]); i++)
		bad += one(lens[i], 0) + one(lens[i], 1);
	/* an unmapped source fails and gives nothing */
	kr = vm_read(mach_task_self(), 0x1000, 64, &out, &cnt);
	printf("unmapped: kr %#x: %s\n", kr, kr != 0 ? "ok" : "FAILED");
	bad += kr == 0;
	return (bad != 0);
}
