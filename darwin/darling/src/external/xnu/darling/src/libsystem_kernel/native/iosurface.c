/*
 * Native kernel (DARLING_NATIVE_KERNEL: FreeBSD with darwin.ko).
 *
 * On Linux, these reach darlingserver's IOSurface service, which lets a surface
 * be found by its ID in other processes (IOSurfaceLookup, global surfaces) and
 * records which processes hold it (emulation/src/linux_premigration/ext/
 * for-iosurface.c). A native kernel has no darlingserver and no such service
 * yet, so each call fails with ENOSYS. IOSurface.framework then keeps the
 * surface to its own process (service ID 0), the path it takes when the
 * service can't register a surface: surfaces work within a process, and a
 * lookup from another process fails.
 */
#include <errno.h>
#include <stdint.h>

#define VISIBLE __attribute__((visibility("default")))

VISIBLE
int __darling_iosurface_retain(int memory, uint32_t id_hint, uint32_t flags,
    uint32_t counter_offset, uint32_t* surface_id)
{
	return ENOSYS;
}

VISIBLE
int __darling_iosurface_release(uint32_t surface_id)
{
	return ENOSYS;
}

VISIBLE
int __darling_iosurface_lookup(uint32_t surface_id, int* memory)
{
	return ENOSYS;
}

VISIBLE
int __darling_iosurface_publish_gpu_buffer(uint32_t surface_id, int buffer,
    void* info, int* published)
{
	return ENOSYS;
}

VISIBLE
int __darling_iosurface_copy_gpu_buffer(uint32_t surface_id, void* info,
    int* buffer)
{
	return ENOSYS;
}

VISIBLE
int __darling_iosurface_set_usage(uint32_t surface_id, uint32_t usage)
{
	return ENOSYS;
}

VISIBLE
int __darling_iosurface_get_state(uint32_t surface_id, uint32_t* holders,
    uint32_t* memory_users, uint32_t* flags)
{
	return ENOSYS;
}
