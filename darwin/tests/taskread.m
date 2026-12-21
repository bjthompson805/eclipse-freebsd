/*
 * taskread PID SIZE: another process's regions of exactly SIZE bytes,
 * read with mach_vm_read, and how many of their bytes are not zero.
 * WindowServer's textures of the Dock's icons (256x256 RGBA16F, 6 levels,
 * 704512 bytes, managed storage) reached the host all zero: this tells
 * whether WindowServer's own copy of them holds the pixels.
 * Build: sh foundtest.sh taskread; run in the Apple jail as root.
 */
#import <Foundation/Foundation.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <stdio.h>
#include <stdlib.h>

int
main(int argc, char **argv)
{
	mach_port_t task;
	mach_vm_address_t addr = 0;
	mach_vm_size_t size, want;
	vm_region_basic_info_data_64_t info;
	mach_msg_type_number_t cnt;
	mach_port_t obj;
	kern_return_t kr;
	int pid, nfound = 0, nregions = 0;

	if (argc < 3) {
		fprintf(stderr, "usage: taskread PID SIZE\n");
		return (2);
	}
	setvbuf(stdout, NULL, _IONBF, 0);
	pid = atoi(argv[1]);
	want = strtoull(argv[2], NULL, 0);
	kr = task_for_pid(mach_task_self(), pid, &task);
	if (kr != KERN_SUCCESS) {
		printf("task_for_pid(%d): %#x\n", pid, kr);
		return (1);
	}
	for (;; addr += size) {
		vm_offset_t data;
		mach_msg_type_number_t dcnt;
		size_t nonzero = 0, i;

		cnt = VM_REGION_BASIC_INFO_COUNT_64;
		kr = mach_vm_region(task, &addr, &size, VM_REGION_BASIC_INFO_64,
		    (vm_region_info_t)&info, &cnt, &obj);
		if (kr != KERN_SUCCESS) {
			printf("mach_vm_region at %#llx: %#x, after %d regions\n",
			    (unsigned long long)addr, kr, nregions);
			break;
		}
		nregions++;
		if (want == 0)
			printf("%#llx %llu\n", (unsigned long long)addr,
			    (unsigned long long)size);
		if (size != want)
			continue;
		nfound++;
		kr = mach_vm_read(task, addr, size, &data, &dcnt);
		if (kr != KERN_SUCCESS) {
			printf("%#llx: mach_vm_read: %#x\n",
			    (unsigned long long)addr, kr);
			continue;
		}
		for (i = 0; i < dcnt; i++)
			nonzero += ((const uint8_t *)data)[i] != 0;
		printf("%#llx-%#llx prot %d/%d shared %d: %zu of %u not zero\n",
		    (unsigned long long)addr, (unsigned long long)(addr + size),
		    info.protection, info.max_protection, info.shared, nonzero,
		    dcnt);
		mach_vm_deallocate(mach_task_self(), data, dcnt);
	}
	printf("%d regions of %llu bytes\n", nfound, (unsigned long long)want);
	return (0);
}
