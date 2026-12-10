/*
 * DARLING_NATIVE_KERNEL: dyld on a kernel with Darwin's ABI (FreeBSD with
 * darwin.ko). Darling's dyld calls into its emulation layer for these; here
 * they get native answers, and the code around them (code signing setup,
 * segment sealing, ELF host libraries) stays as Darling has it, idle.
 */

#include <errno.h>
#include <stddef.h>
#include <mach/message.h>
#include <os/tsd.h>

/* No darlingserver, so no code signing configuration: dyld keeps its defaults. */
int __darling_get_system_config(void *config)
{
	(void)config;
	return -1;
}

/* Only reached when the (absent) configuration asks for sealed images. */
int __darling_mseal_range(void *addr, size_t len, int prot)
{
	(void)addr; (void)len; (void)prot;
	return -ENOSYS;
}

/* Darling turns Linux signals into Mach exceptions here; the kernel does that itself. */
void sigexc_setup(void)
{
}

/* No ELF host libraries. */
void *elfcalls_get_pointer(void)
{
	return NULL;
}

size_t elfcalls_get_size(void)
{
	return 0;
}

/* Apple's TSD base: tpidrro_el0, which the kernel sets per thread. */
void *sys_thread_get_tsd_base(void)
{
	return _os_tsd_get_base();
}

/* MIG stubs ask libdispatch to attach a voucher; dyld has no libdispatch. */
boolean_t voucher_mach_msg_set(mach_msg_header_t *msg)
{
	(void)msg;
	return 0;
}
