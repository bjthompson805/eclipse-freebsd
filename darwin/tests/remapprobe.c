/*
 * remapprobe [PID]: what dyld's RemoteBuffer gets from the kernel.
 * PerfPowerServices died (SIGBUS) in dyld_process_create_for_task's
 * memcpy from a mapping with no access.  This calls mach_vm_remap_new and
 * mach_vm_remap the way dyld does (cur VM_PROT_NONE, max VM_PROT_READ,
 * VM_FLAGS_ANYWHERE | RESILIENT_CODESIGN | RESILIENT_MEDIA, copy), on this
 * task's own memory (or PID's, by task_for_pid), prints the result and the
 * new mapping's region info, then dyld_process_create_for_task.
 * Build: sh semtest.sh remapprobe; run in the Apple jail as root.
 */
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef struct dyld_process_s *dyld_process_t;
dyld_process_t dyld_process_create_for_task(task_t task, kern_return_t *kr);
void dyld_process_dispose(dyld_process_t process);

kern_return_t mach_vm_remap_new(vm_map_t, mach_vm_address_t *,
    mach_vm_size_t, mach_vm_offset_t, int, vm_map_read_t, mach_vm_address_t,
    boolean_t, vm_prot_t *, vm_prot_t *, vm_inherit_t);

static int data_page[4096] = { 1, 2, 3 };

static void
region(const char *what, mach_vm_address_t addr)
{
	vm_region_basic_info_data_64_t info;
	mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
	mach_vm_address_t a = addr;
	mach_vm_size_t size;
	mach_port_t obj;
	kern_return_t kr;

	kr = mach_vm_region(mach_task_self(), &a, &size,
	    VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &cnt, &obj);
	printf("  %s %#llx: region %#x: %#llx+%#llx prot %d/%d\n", what,
	    (unsigned long long)addr, kr, (unsigned long long)a,
	    (unsigned long long)size, info.protection, info.max_protection);
}

static void
try(const char *name, int isnew, task_t task, mach_vm_address_t src,
    mach_vm_size_t size)
{
	mach_vm_address_t local = 0;
	vm_prot_t cur = VM_PROT_NONE, max = VM_PROT_READ;
	kern_return_t kr;

	if (isnew)
		kr = mach_vm_remap_new(mach_task_self(), &local, size, 0,
		    VM_FLAGS_ANYWHERE | VM_FLAGS_RESILIENT_CODESIGN |
		    VM_FLAGS_RESILIENT_MEDIA, task, src, 1, &cur, &max,
		    VM_INHERIT_NONE);
	else
		kr = mach_vm_remap(mach_task_self(), &local, size, 0,
		    VM_FLAGS_ANYWHERE | VM_FLAGS_RESILIENT_CODESIGN |
		    VM_FLAGS_RESILIENT_MEDIA, task, src, 1, &cur, &max,
		    VM_INHERIT_NONE);
	printf("%s(src %#llx, %#llx): %#x local %#llx cur %d max %d\n", name,
	    (unsigned long long)src, (unsigned long long)size, kr,
	    (unsigned long long)local, cur, max);
	if (kr == KERN_SUCCESS) {
		region("local", local);
		mach_vm_deallocate(mach_task_self(), local, size);
	}
}

int
main(int argc, char **argv)
{
	task_t task = mach_task_self();
	dyld_process_t p;
	kern_return_t kr;
	mach_vm_address_t src = (mach_vm_address_t)(uintptr_t)data_page;

	setvbuf(stdout, NULL, _IONBF, 0);
	if (argc > 1) {
		kr = task_for_pid(mach_task_self(), atoi(argv[1]), &task);
		printf("task_for_pid(%s): %#x\n", argv[1], kr);
		if (kr != KERN_SUCCESS)
			return (1);
	}
	if (argc > 2)
		src = strtoull(argv[2], NULL, 16);
	if (getenv("AII") != NULL) {
		struct task_dyld_info di;
		mach_msg_type_number_t n = TASK_DYLD_INFO_COUNT;
		uint64_t *w;

		kr = task_info(mach_task_self(), TASK_DYLD_INFO,
		    (task_info_t)&di, &n);
		printf("TASK_DYLD_INFO: %#x addr %#llx size %#llx format %d\n",
		    kr, (unsigned long long)di.all_image_info_addr,
		    (unsigned long long)di.all_image_info_size,
		    di.all_image_info_format);
		region("aii", di.all_image_info_addr);
		w = (uint64_t *)(uintptr_t)di.all_image_info_addr;
		for (size_t i = 0; i < di.all_image_info_size / 8; i++) {
			printf("  +%#04zx %#018llx\n", i * 8,
			    (unsigned long long)w[i]);
			if (w[i] >> 32 >= 1 && w[i] >> 32 < 0x10000)
				region("    ->", w[i]);
		}
	}
	region("src", src);
	try("mach_vm_remap_new", 1, task, src, 64);
	try("mach_vm_remap", 0, task, src, 64);
	for (int i = 0; i < (getenv("N") ? atoi(getenv("N")) : 1); i++) {
		kr = 0;
		p = dyld_process_create_for_task(task, &kr);
		printf("dyld_process_create_for_task #%d: %p kr %#x\n", i,
		    (void *)p, kr);
		if (p != NULL && getenv("KEEP") == NULL)
			dyld_process_dispose(p);
	}
	return (0);
}
