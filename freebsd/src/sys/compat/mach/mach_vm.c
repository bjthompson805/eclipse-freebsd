/*-
 * Copyright (c) 2014-2015, Matthew Macy <mmacy@nextbsd.org>
 * Copyright (c) 2021-2022 Zoe Knox <zoe@pixin.net>
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 *
 *  1. Redistributions of source code must retain the above copyright notice,
 *     this list of conditions and the following disclaimer.
 *
 *  2. Neither the name of Matthew Macy nor the names of its
 *     contributors may be used to endorse or promote products derived from
 *     this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE
 * LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */


#include <sys/cdefs.h>
__FBSDID("$FreeBSD$");

#include <sys/types.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/hash.h>
#include <sys/limits.h>
#include <sys/mount.h>
#include <sys/proc.h>
#include <sys/rwlock.h>
#include <sys/mman.h>
#include <sys/malloc.h>
#include <sys/file.h>
#include <sys/filedesc.h>
#include <sys/exec.h>
#include <sys/sysproto.h>
#include <sys/uio.h>
#include <sys/vnode.h>

#include <sys/ktrace.h>

#include <vm/vm.h>
#include <vm/vm_param.h>
#include <vm/pmap.h>
#include <vm/vm_map.h>
#include <vm/vm_object.h>
#include <vm/vm_page.h>
#include <vm/vm_pager.h>
#include <vm/vm_extern.h>
#include <vm/vm_kern.h>

#include <sys/mach/mach_types.h>
#include <sys/mach/mach_vm.h>
#include <sys/mach/ipc/ipc_kmsg.h>
#include <sys/mach/thread.h>
#include <sys/mach/mach_vm_server.h>
#include <sys/mach/vm_map_server.h>
#include <sys/mach/host_priv_server.h>


extern vm_size_t	msg_ool_size_small;

int mach_vm_map_page_query(vm_map_t target_map, vm_offset_t offset, integer_t *disposition, integer_t *ref_count);
int mach_vm_mapped_pages_info(vm_map_t task, page_address_array_t *pages, mach_msg_type_number_t *pagesCnt);
int mach_vm_wire_32(
	host_priv_t host_priv,
	vm_map_t task,
	vm_address_t address,
	vm_size_t size,
	vm_prot_t desired_access
	);


/*
 * mach_vm_map() of anonymous memory, with xnu's placement rules
 * (osfmk/vm/vm_map.c vm_map_enter):
 *  - VM_FLAGS_ANYWHERE: any free range, aligned to mask + 1 when the mask is
 *    a power of two less one.
 *  - fixed (no ANYWHERE): exactly at *address; an occupied range fails
 *    (ENOMEM: KERN_NO_SPACE), unless VM_FLAGS_OVERWRITE, which replaces what
 *    is there. libmalloc maps over its own reservations that way and uses the
 *    address it asked for, so landing anywhere else is not an option.
 * The new range gets cur/max protection and the inheritance asked for
 * (Mach's VM_INHERIT_* match FreeBSD's but for 3, Mach's DONATE_COPY,
 * FreeBSD's ZERO: it is treated as COPY). Returns an errno: ENOMEM when the
 * range does not fit or is taken, EINVAL for a bad size or range.
 *
 * NextBSD's version searched for space even for fixed requests (so they
 * could land elsewhere), ignored VM_FLAGS_OVERWRITE, aligned one bit too
 * coarsely (ffs() of mask + 1), and stored mmap flags in map->flags, which
 * are the vm_map's own (MAP_ASLR, MAP_WXORX, MAP_WIREFUTURE, ...).
 *
 * A named memory entry is mapped through mach_vm_map_object()
 * (mach_memory_entry.c): obj at objoff, with the cow flags given; the
 * caller's reference on obj becomes the mapping's when it succeeds.
 */
int
mach_vm_map(vm_map_t map, mach_vm_address_t *address, mach_vm_size_t _size,
			mach_vm_offset_t _mask, int _flags, mem_entry_name_port_t object __unused,
			memory_object_offset_t offset __unused, boolean_t copy __unused,
			vm_prot_t cur_protection, vm_prot_t max_protection, vm_inherit_t inh)
{

	return (mach_vm_map_object(map, address, _size, _mask, _flags, NULL,
	    0, 0, cur_protection, max_protection, inh));
}

int
mach_vm_map_object(vm_map_t map, mach_vm_address_t *address,
    mach_vm_size_t _size, mach_vm_offset_t _mask, int _flags, vm_object_t obj,
    vm_ooffset_t objoff, int cow, vm_prot_t cur_protection,
    vm_prot_t max_protection, vm_inherit_t inh)
{
	vm_offset_t addr;
	vm_size_t size;
	int find_space, rv;

	size = round_page(_size);
	if (size == 0 || size < _size)
		return (EINVAL);
	if (inh == VM_INHERIT_DONATE_COPY)
		inh = VM_INHERIT_COPY;
	else if (inh > VM_INHERIT_DONATE_COPY)
		return (EINVAL);

	if ((_flags & VM_FLAGS_ANYWHERE) == 0) {
		addr = trunc_page(*address);
		/* Darwin never maps page 0 */
		if (addr == 0)
			return (ENOMEM);
		if (addr < vm_map_min(map) || addr + size > vm_map_max(map) ||
		    addr + size < addr)
			return (EINVAL);
		rv = vm_map_fixed(map, obj, objoff, addr, size, cur_protection,
		    max_protection,
		    cow | ((_flags & VM_FLAGS_OVERWRITE) ? 0 : MAP_CHECK_EXCL));
	} else {
		addr = 0;
		if (_mask != 0 && (_mask & (_mask + 1)) == 0 &&
		    _mask + 1 > PAGE_SIZE)
			find_space = VMFS_ALIGNED_SPACE(flsll(_mask));
		else
			find_space = VMFS_ANY_SPACE;
		rv = vm_map_find(map, obj, objoff, &addr, size, 0, find_space,
		    cur_protection, max_protection, cow);
	}
	if (rv != KERN_SUCCESS)
		return (rv == KERN_INVALID_ADDRESS ? EINVAL : ENOMEM);

	if (inh != VM_INHERIT_DEFAULT)
		(void)vm_map_inherit(map, addr, addr + size, inh);
	*address = addr;
	return (0);
}

int
vm_allocate(vm_map_t map, vm_offset_t *addr, size_t _size, int flags)
{

	return (mach_vm_allocate(map, addr, _size, flags));
}

int
mach_vm_allocate(vm_map_t map, vm_offset_t *addr, size_t _size, int flags)
{
	size_t size = round_page(_size);
	vm_offset_t start, daddr;
	vm_prot_t prot, protmax;
	int err;

	prot = VM_PROT_READ|VM_PROT_WRITE;
	protmax = VM_PROT_ALL;
	KASSERT(addr != NULL, ("invalid addr passed"));
#if defined(INVARIANTS) && defined(__LP64__)
	start = 1UL<<32;
#else
	start = 0;
#endif

	daddr = trunc_page(*addr);
	vm_map_lock(map);
	if ((flags & VM_FLAGS_ANYWHERE) &&
		((daddr = vm_map_findspace(map, start, size)) == (vm_map_max(map)-size+1) )) {
	  err = ENOMEM;
	  goto error;
	} else {
		err = EINVAL;
		/* Address range must be all in user VM space. */
		if (daddr < vm_map_min(map) ||
		    daddr + size > vm_map_max(map))
		  goto error;
		if (daddr + size < daddr)
		  goto error;
	}
	if (vm_map_insert(map, NULL, 0, daddr, daddr + size, prot, protmax, 0)) {
	  err = EFAULT;
	  goto error;
	}
	vm_map_unlock(map);
	*addr = daddr;
	return (0);
 error:
	vm_map_unlock(map);
	return (err);
}

int
vm_deallocate(vm_map_t map, vm_offset_t addr, size_t len)
{

	return (mach_vm_deallocate(map, addr, len));
}

int
mach_vm_deallocate(vm_map_t target __unused, mach_vm_address_t addr, mach_vm_size_t len)
{
	struct munmap_args cup;

	cup.addr = (void *)addr;
	cup.len = len;
	return (sys_munmap(curthread, &cup));
}

int
mach_vm_protect(vm_map_t target_task __unused, vm_offset_t addr, size_t len,
				boolean_t setmax __unused, vm_prot_t prot)
{
	struct mprotect_args cup;

	cup.addr = (void *)addr;
	cup.len = len;
	cup.prot = prot;

	return (sys_mprotect(curthread, &cup));
}


int
mach_vm_inherit(vm_map_t target_task, mach_vm_address_t address, mach_vm_size_t size,
				vm_inherit_t new_inheritance)
{
	struct minherit_args cup;
	int error;

	cup.addr = (void *)address;
	cup.len = size;
	cup.inherit = new_inheritance;

	if ((error = sys_minherit(curthread, &cup)) != 0)
		return (KERN_FAILURE);

	return (0);
}

int
mach_vm_map_page_query(
	vm_map_t target_map,
	vm_offset_t offset,
	integer_t *disposition,
	integer_t *ref_count
)
{
	return (KERN_NOT_SUPPORTED);
}

int
_mach_make_memory_entry(
	vm_map_t target_task,
	memory_object_size_t *size,
	memory_object_offset_t offset,
	int32_t permission,	/* FreeBSD's vm_prot_t is a byte: MAP_MEM_ flags */
	mem_entry_name_port_t *object_handle,
	mem_entry_name_port_t parent_handle
)
{

	/* mach_memory_entry.c */
	return (mach_memory_entry_make(target_task, size, offset, permission,
	    object_handle, parent_handle));
}

int
mach_make_memory_entry(vm_map_t target_task, vm_size_t *size,
					   vm_offset_t offset, int32_t permission,
					   mem_entry_name_port_t *object_handle,
					   mem_entry_name_port_t parent_handle)
{
	memory_object_size_t size64 = *size;
	int kr;

	kr = mach_memory_entry_make(target_task, &size64, offset, permission,
	    object_handle, parent_handle);
	if (kr == KERN_SUCCESS)
		*size = (vm_size_t)size64;
	return (kr);
}


int
mach_make_memory_entry_64(vm_map_t target_task, memory_object_size_t *size,
						  memory_object_offset_t offset, int32_t permission,
						  mach_port_t *object_handle,
						  mem_entry_name_port_t parent_handle)
{

	return (mach_memory_entry_make(target_task, size, offset, permission,
	    object_handle, parent_handle));
}


int
mach_vm_msync(vm_map_t target_task, mach_vm_address_t addr, mach_vm_size_t size,
		vm_sync_t flags)
{
	struct msync_args cup;
	int error;

	/* convert_port_to_map() gives VM_MAP_NULL for a bad port (#300). */
	if (target_task == VM_MAP_NULL)
		return (KERN_INVALID_ARGUMENT);
	cup.addr = (void *)addr;
	cup.len = size;
	cup.flags = 0;
	if (flags & VM_SYNC_ASYNCHRONOUS)
		cup.flags |= MS_ASYNC;
	if (flags & VM_SYNC_SYNCHRONOUS)
		cup.flags |= MS_SYNC;
	if (flags & VM_SYNC_INVALIDATE)
		cup.flags |= MS_INVALIDATE;
	error = sys_msync(curthread, &cup);
	
	if (error)
		return (KERN_FAILURE);
	return (0);
}

/*
 * The object behind [start, start + size) of map, referenced, and start's
 * offset in it, for a copy-on-write mapping that stands for a copy; false
 * when the bytes have to be copied instead.
 *
 * Only anonymous memory in one map entry that can't be written in place:
 *  - held copy-on-write already (a write there gets a new object first), or
 *  - read-only, and mapped nowhere else.  The entry becomes copy-on-write
 *    here, as fork(2) makes it (vm_map_copy_entry), so a write after a later
 *    vm_protect() doesn't reach the copy.
 * Writable memory is left to the byte copy: its pages may be mapped by the
 * GPU (darwin-display-host), which wouldn't follow the source to its new pages.
 */
bool
mach_vm_cow_source(vm_map_t map, vm_offset_t start, vm_size_t size,
    vm_object_t *objp, vm_ooffset_t *offp)
{
	vm_map_entry_t entry;
	vm_object_t obj;
	bool ok = false;

	vm_map_lock(map);
	if (!vm_map_lookup_entry(map, start, &entry) ||
	    size > entry->end - start ||
	    (entry->eflags & (MAP_ENTRY_IS_SUB_MAP | MAP_ENTRY_GUARD)) != 0 ||
	    (entry->protection & VM_PROT_READ) == 0 ||
	    entry->wired_count != 0 ||
	    (obj = entry->object.vm_object) == NULL ||
	    (obj->flags & OBJ_ANON) == 0)
		goto out;
	if ((entry->eflags & MAP_ENTRY_NEEDS_COPY) == 0) {
		if ((entry->protection & VM_PROT_WRITE) != 0)
			goto out;
		VM_OBJECT_WLOCK(obj);
		if ((obj->flags & OBJ_ONEMAPPING) != 0) {
			/* entries beside this one keep their own pages */
			vm_object_split(entry);
			obj = entry->object.vm_object;
		} else if (obj->ref_count != 1) {
			VM_OBJECT_WUNLOCK(obj);
			goto out;
		}
		VM_OBJECT_WUNLOCK(obj);
		entry->eflags |= MAP_ENTRY_COW | MAP_ENTRY_NEEDS_COPY;
	}
	VM_OBJECT_WLOCK(obj);
	vm_object_reference_locked(obj);
	vm_object_clear_flag(obj, OBJ_ONEMAPPING);
	VM_OBJECT_WUNLOCK(obj);
	*objp = obj;
	*offp = entry->offset + (start - entry->start);
	ok = true;
out:
	vm_map_unlock(map);
	return (ok);
}

/*
 * Whether [start, start + size) of map is plain read-write memory that
 * nothing has touched yet (vm_allocate's), so that a new mapping can take
 * its place unseen.
 */
static bool
mach_vm_untouched(vm_map_t map, vm_offset_t start, vm_size_t size)
{
	vm_map_entry_t entry;
	vm_object_t obj;
	vm_pindex_t pi, end;
	bool ok = false;

	vm_map_lock_read(map);
	if (!vm_map_lookup_entry(map, start, &entry) ||
	    size > entry->end - start || entry->eflags != 0 ||
	    entry->protection != (VM_PROT_READ | VM_PROT_WRITE) ||
	    entry->max_protection != VM_PROT_ALL ||
	    entry->inheritance != VM_INHERIT_DEFAULT ||
	    entry->wired_count != 0)
		goto out;
	if ((obj = entry->object.vm_object) == NULL) {
		ok = true;
		goto out;
	}
	VM_OBJECT_WLOCK(obj);
	if ((obj->flags & OBJ_ANON) != 0 && obj->backing_object == NULL &&
	    ((obj->flags & OBJ_ONEMAPPING) != 0 || obj->ref_count == 1)) {
		pi = OFF_TO_IDX(entry->offset + (start - entry->start));
		end = pi + atop(size);
		while (pi < end && vm_page_lookup(obj, pi) == NULL &&
		    !vm_pager_has_page(obj, pi, NULL, NULL))
			pi++;
		ok = pi == end;
	}
	VM_OBJECT_WUNLOCK(obj);
out:
	vm_map_unlock_read(map);
	return (ok);
}

/*
 * mach_vm_copy (xnu's vm_copy): size bytes at src copied to dst, in the
 * calling task's map (XXX a remote task's isn't done), any alignment, as
 * xnu's (vm_map_copyin, then overwrite: the source as it was, so
 * overlapping ranges copy right).
 *
 * Whole pages from memory that can't change in place to memory just
 * allocated are shared copy-on-write, as xnu's are.  LaunchServices copies
 * its database (10 MB) this way in every process that asks lsd for it:
 * with the bytes copied, 70 processes of a macOS session held 700 MB of
 * the same pages (2026-12-30).
 *
 * This refused anything not on page
 * boundaries with KERN_INVALID_ARGUMENT; CoreGraphics' bitmap copies
 * don't check, and the Dock's icons, copied out of its icon cache file at
 * offsets within pages, were left zero: every start with the cache there
 * had a blank Dock.
 */
#define	MACH_VM_COPY_CHUNK	(16 * PAGE_SIZE)
#define	MACH_VM_COPY_COW_MIN	(16 * PAGE_SIZE)	/* less: just copied */

int
mach_vm_copy(vm_map_t target_task, mach_vm_address_t src, mach_vm_size_t size,
		mach_vm_address_t dst)
{
	mach_vm_size_t done, n, off;
	vm_object_t obj;
	vm_ooffset_t objoff;
	char *tmpbuf;
	bool backward;

	/* convert_port_to_map() gives VM_MAP_NULL for a bad port (#300). */
	if (target_task == VM_MAP_NULL)
		return (KERN_INVALID_ARGUMENT);
	if (size == 0)
		return (KERN_SUCCESS);
	if (src + size < src || dst + size < dst)
		return (KERN_INVALID_ADDRESS);
	if (size >= MACH_VM_COPY_COW_MIN &&
	    ((src | dst | size) & PAGE_MASK) == 0 &&
	    (dst >= src + size || src >= dst + size) &&
	    target_task == &curproc->p_vmspace->vm_map &&
	    mach_vm_untouched(target_task, dst, size) &&
	    mach_vm_cow_source(target_task, src, size, &obj, &objoff)) {
		if (vm_map_fixed(target_task, obj, objoff, dst, size,
		    VM_PROT_READ | VM_PROT_WRITE, VM_PROT_ALL,
		    MAP_COPY_ON_WRITE) == KERN_SUCCESS)
			return (KERN_SUCCESS);
		vm_object_deallocate(obj);
		return (KERN_RESOURCE_SHORTAGE);
	}
	/* a destination over the source's tail: from the end */
	backward = dst > src && dst < src + size;
	tmpbuf = malloc(MACH_VM_COPY_CHUNK, M_TEMP, M_WAITOK);
	for (done = 0; done < size; done += n) {
		n = MIN(size - done, MACH_VM_COPY_CHUNK);
		off = backward ? size - done - n : done;
		if (copyin((void *)(src + off), tmpbuf, n) != 0 ||
		    copyout(tmpbuf, (void *)(dst + off), n) != 0) {
			free(tmpbuf, M_TEMP);
			return (KERN_INVALID_ADDRESS);
		}
	}
	free(tmpbuf, M_TEMP);
	return (KERN_SUCCESS);
}

int
mach_vm_read(vm_map_t map, mach_vm_address_t addr, mach_vm_size_t size,
			 vm_offset_t *data, mach_msg_type_number_t *dataCnt)
{
	vm_map_copy_t copy;

	/* convert_port_to_map() gives VM_MAP_NULL for a bad port (#300). */
	if (map == VM_MAP_NULL)
		return (KERN_INVALID_ARGUMENT);
	/*
	 * As xnu's: the range of the target map, exactly size bytes, as a
	 * copy object. The reply's out-of-line descriptor carries it and
	 * the message's receipt maps it into the caller (ipc_kmsg.c), as
	 * for any other out-of-line data.
	 */
	if (vm_map_copyin(map, addr, size, FALSE, &copy) != KERN_SUCCESS)
		return (KERN_INVALID_ADDRESS);
	*data = (vm_offset_t)copy;
	*dataCnt = size;
	return (KERN_SUCCESS);
}


/*
 * mach_vm_write -
 * Overwrite the specified address range with the data provided
 * (from the current map).
 */
kern_return_t
mach_vm_write(
	vm_map_t			map,
	mach_vm_address_t		address,
	vm_offset_t			data,
	mach_msg_type_number_t	size __unused)
{
	if (map == VM_MAP_NULL)
		return KERN_INVALID_ARGUMENT;

	return vm_map_copy_overwrite(map, (vm_map_address_t)address,
		(vm_map_copy_t) data, FALSE /* interruptible XXX */);
}

int
mach_vm_machine_attribute(vm_map_t target_task, mach_vm_address_t addr, mach_vm_size_t size,
						  vm_machine_attribute_t attribute, vm_machine_attribute_val_t *valuep)
{
	int error = 0;
	vm_machine_attribute_val_t value;

	/* convert_port_to_map() gives VM_MAP_NULL for a bad port (#300). */
	if (target_task == VM_MAP_NULL)
		return (KERN_INVALID_ARGUMENT);
	if ((error = copyin(valuep, &value, sizeof(value))))
		return (KERN_PROTECTION_FAILURE);

	switch (attribute) {
	case MATTR_CACHE:
		switch(value) {
		case MATTR_VAL_CACHE_FLUSH:
		case MATTR_VAL_DCACHE_FLUSH:
		case MATTR_VAL_ICACHE_FLUSH:
		case MATTR_VAL_CACHE_SYNC:
#ifdef notyet
			error = cpu_mach_vm_machine_attribute(target_task, addr, size, &value);
#endif
			break;
		default:
#ifdef DEBUG_MACH
			printf("unimplemented value %d\n", value);
#endif
			error = EINVAL;
			break;
		}
		break;

	case MATTR_MIGRATE:
	case MATTR_REPLICATE:
	default:
#ifdef DEBUG_MACH
		printf("unimplemented attribute %d\n", attribute);
#endif
		error = EINVAL;
		break;
	}


	if (error)
		return (KERN_FAILURE);

	return (copyout(&value, valuep, sizeof(value)));
}

/*
 *	vm_map_entry_dispose:	[ internal use only ]
 *
 *	Inverse of vm_map_entry_create.
 */
#define	vm_map_entry_dispose(map, entry)		\
MACRO_BEGIN						\
	assert((entry) != (map)->first_free &&		\
	       (entry) != (map)->hint);			\
	_vm_map_entry_dispose(&(map)->hdr, (entry));	\
MACRO_END

#define	vm_map_copy_entry_dispose(map, entry) \
	_vm_map_entry_dispose(&(copy)->cpy_hdr, (entry))

#ifdef notused
static uma_zone_t vm_map_entry_zone;
static uma_zone_t vm_map_kentry_zone;

static void
_vm_map_entry_dispose(
	register struct vm_map_header	*map_header,
	register vm_map_entry_t		entry)
{
	uma_zone_t		zone;

	if (map_header->entries_pageable)
	    zone = vm_map_entry_zone;
	else
	    zone = vm_map_kentry_zone;

	uma_zfree(zone, entry);
}
#endif

/*
 *	Routine: vm_map_copyin_internal [internal use only]
 *
 *	Description:
 *		Copy in data to a kernel buffer from space in the
 *		source map. The original space may be optionally
 *		deallocated.
 *
 *		If successful, returns a new copy object.
 */
static kern_return_t
vm_map_copyin_internal(
	vm_map_t	src_map,
	vm_map_offset_t	src_addr,
	vm_map_size_t	len,
	boolean_t	src_destroy,
	vm_map_copy_t	*copy_result)
{
	kern_return_t kr;
	vm_map_copy_t copy;
	vm_size_t size;

	if ((vm_size_t) len != len) {
		/* "len" is too big and doesn't fit in a "vm_size_t" */
		return KERN_RESOURCE_SHORTAGE;
	}
	size =  (vm_size_t) (sizeof(struct vm_map_copy) + len);
	/*
	 * A user-map source is copied in with copyinmap(), which may
	 * fault and sleep, so no non-sleepable lock can be held here and
	 * the allocation may sleep too. A kernel_map source comes from a
	 * kernel MIG reply built in server context; keep M_NOWAIT there
	 * and report KERN_RESOURCE_SHORTAGE on failure.
	 */
	copy = (vm_map_copy_t) malloc(size, M_MACH_VM,
	    (src_map == kernel_map ? M_NOWAIT : M_WAITOK) | M_ZERO);
	if (copy == VM_MAP_COPY_NULL) {
		kr = KERN_RESOURCE_SHORTAGE;
		goto fail;
	}
	copy->type = VM_MAP_COPY_KERNEL_BUFFER;
	copy->size = len;
	copy->offset = 0;
	copy->cpy_kalloc_size = size;
	copy->cpy_kdata = (vm_offset_t) (copy + 1);

	if (src_map == kernel_map) {
		memcpy((void *)copy->cpy_kdata, (void *)src_addr, len);
		free((void *)src_addr, M_MACH_VM);
	} else {

		kr = copyinmap(src_map, src_addr, copy->cpy_kdata, (vm_size_t) len);
		if (kr != KERN_SUCCESS) {
			free(copy, M_MACH_VM);
			return kr;
		}
		if (src_destroy) {
			(void) vm_map_remove(
				src_map,
				trunc_page(src_addr),
				round_page(src_addr + len));
		}
	}
	*copy_result = copy;
	return KERN_SUCCESS;
fail:
	if (src_map == kernel_map)
		free((void *)src_addr, M_MACH_VM);
	return (kr);
}

/*
 *	Routine:	vm_map_copyout_kernel_buffer
 *
 *	Description:
 *		Copy out data from a kernel buffer into space in the
 *		destination map. The space may be otpionally dynamically
 *		allocated.
 *
 *		If successful, consumes the copy object.
 *		Otherwise, the caller is responsible for it.
 */
static kern_return_t
vm_map_copyout_kernel_buffer(
	vm_map_t	map,
	vm_offset_t	*addr,	/* IN/OUT */
	vm_map_copy_t	copy,
	boolean_t	overwrite)
{
	kern_return_t kr = KERN_SUCCESS;

	if (!overwrite) {

		/*
		 * Allocate space in the target map for the data
		 */
		*addr = 0;
		kr = mach_vm_allocate(map, addr, round_page(copy->size), VM_FLAGS_ANYWHERE);
		if (kr != KERN_SUCCESS)
			return(kr);
	}

	/*
	 * Copyout the data from the kernel buffer to the target map.
	 */
	if (current_map() == map) {
		/*
		 * If the target map is the current map, just do
		 * the copy.
		 */
		if (copyout((char *)copy->cpy_kdata, (char *)*addr,
				copy->size)) {
			/*
			 * Not consumed on failure: the caller discards the
			 * copy, so release only the mapping made above.
			 */
			if (!overwrite) {
				(void) mach_vm_deallocate(map, *addr,
				    round_page(copy->size));
				*addr = 0;
			}
			return (KERN_INVALID_ADDRESS);
		}
	}
	else {
		panic("unexpected map %p", map);
#if 0
		vm_map_t oldmap;

		/*
		 * If the target map is another map, assume the
		 * target's address space identity for the duration
		 * of the copy.
		 */
		vm_map_reference(map);
		oldmap = vm_map_switch(map);

		if (copyout((char *)copy->cpy_kdata, (char *)*addr,
				copy->size)) {
			kr = KERN_INVALID_ADDRESS;
		}

		(void) vm_map_switch(oldmap);
		vm_map_deallocate(map);
#endif
		return (KERN_NOT_SUPPORTED);
	}

	free(copy, M_MACH_VM);

	return(kr);
}



/*
 * vm_map_copyin — capture a user-space range into a vm_map_copy_t
 * the MIG send path then transports as OOL data.
 *
 * The historical Apple implementation had THREE branches:
 *   1. len < MSG_OOL_SIZE_SMALL → vm_map_copyin_internal (KERNEL_BUFFER
 *      copy, kalloc + copyinmap).
 *   2. src_map == kernel_map → same kernel-buffer path.
 *   3. len ≥ MSG_OOL_SIZE_SMALL on a user map → object-sharing path
 *      (lookup entry, clip, vm_object_reference, COW the source,
 *      vm_map_copyin_object). Cheap on Apple where vm_map_copyout
 *      maps the shared object into the destination process with the
 *      source's pages visible through it.
 *
 * Branch 3 is silently broken on FreeBSD: anon vm_objects are
 * private/COW per process, so when vm_map_copyout calls vm_map_find
 * to map the source's anon object into the destination, the
 * destination gets a fresh demand-zero view of the object, not the
 * source pages. launchctl list (20 MiB GETJOBS OOL response) hit
 * this and got 20 MiB of zeros; launch_data_unpack rejected it
 * with EINVAL at offset 24 (decoded type=0, default case).
 *
 * Policy (nextbsd/nextbsd#66): every caller goes through the
 * kernel-buffer copy, and no VM_MAP_COPY_OBJECT copy is produced or
 * consumed. A shared-page or refcounted-COW transport was considered
 * and rejected: the userland leak that motivated it was fixed in
 * libmach (nextbsd-userland PR #88), and what remains is a transient
 * kernel allocation the size of the message body on rare large OOL
 * messages. User-map sources sleep for that allocation; kernel_map
 * sources fail KERN_RESOURCE_SHORTAGE. See bsd01 debug session
 * 2026-05-23 in the commit log for the original zero-fill bug.
 */
kern_return_t
vm_map_copyin(
	vm_map_t		src_map,
	vm_map_address_t	src_addr,
	vm_map_size_t		len,
	boolean_t		src_destroy,
	vm_map_copy_t		*copy_result)
{
	if (len == 0) {
		*copy_result = VM_MAP_COPY_NULL;
		return (KERN_SUCCESS);
	}

	if (round_page(src_addr + len) < src_addr)
		return (KERN_INVALID_ADDRESS);

	return (vm_map_copyin_internal(src_map, src_addr, len,
	    src_destroy, copy_result));
}



/*
 *	Routine:	vm_map_copyout
 *
 *	Description:
 *		Copy out a copy chain ("copy") into newly-allocated
 *		space in the destination map.
 *
 *		If successful, consumes the copy object.
 *		Otherwise, the caller is responsible for it.
 */


kern_return_t
vm_map_copyout(
	vm_map_t		dst_map,
	vm_map_address_t	*dst_addr,	/* OUT */
	vm_map_copy_t		copy)
{

	*dst_addr = 0;
	/*
	 * vm_map_copyin() only ever produces VM_MAP_COPY_KERNEL_BUFFER
	 * copies (see the comment above it); nothing else is supported.
	 */
	if (copy->type == VM_MAP_COPY_KERNEL_BUFFER) {
		return (vm_map_copyout_kernel_buffer(dst_map, dst_addr,
						    copy, FALSE));
	}
	return KERN_NOT_SUPPORTED;
}

/*
 *	Routine:	vm_map_copy_discard
 *
 *	Description:
 *		Dispose of a map copy object (returned by
 *		vm_map_copyin).
 */
void
vm_map_copy_discard(
	vm_map_copy_t	copy)
{

	if (copy == VM_MAP_COPY_NULL)
		return;

	free(copy, M_MACH_VM);
}

kern_return_t
vm_map_copy_overwrite(vm_map_t                dst_map,
					  vm_map_address_t        dst_addr,
					  vm_map_copy_t           copy,
					  boolean_t               interruptible)
{
	return (KERN_NOT_SUPPORTED);
}

int
mach_vm_behavior_set(vm_map_t target_task, mach_vm_address_t address, mach_vm_size_t size, vm_behavior_t new_behavior)
{

	return (KERN_NOT_SUPPORTED);
}

int
mach_vm_page_info(vm_map_t target_task, mach_vm_address_t address,
				  vm_page_info_flavor_t flavor, vm_page_info_t info,
				  mach_msg_type_number_t *infoCnt)
{

		return (KERN_NOT_SUPPORTED);
}

int
mach_vm_page_query(
	vm_map_t target_map,
	mach_vm_offset_t offset,
	integer_t *disposition,
	integer_t *ref_count
)
{

		return (KERN_NOT_SUPPORTED);
}

int
mach_vm_purgable_control(
	vm_map_t target_task,
	mach_vm_address_t address,
	vm_purgable_t control,
	int *state
	)
{

	return (KERN_NOT_SUPPORTED);
}
	
int
mach_vm_read_list(
	vm_map_t target_task,
	mach_vm_read_entry_t data_list,
	natural_t count
	)
{
	return (KERN_NOT_SUPPORTED);
}


int
vm_read_list(
	vm_map_t target_task,
	vm_read_entry_t data_list,
	natural_t count
	)
{
	return (KERN_NOT_SUPPORTED);
}

int
mach_vm_read_overwrite(
	vm_map_t target_task,
	mach_vm_address_t address,
	mach_vm_size_t size,
	mach_vm_address_t data,
	mach_vm_size_t *outsize
)
{
	return (KERN_NOT_SUPPORTED);
}

/*
 * Region queries (xnu's vm_map_region and vm_map_region_recurse_64): the
 * map entry that holds *ADDRESS, or the first one after it, described in
 * the caller's flavor; its start and size go back in *ADDRESS and *SIZE.
 * KERN_INVALID_ADDRESS when no entry is at or above the address: a walk of
 * the whole map ends on it. vm_region, vm_region_64 and the two
 * vm_region_recurse of vm_map.defs come here too (mach_types.h).
 *
 * CoreAnimation asks for each piece of memory it sends to the window
 * server by reference (a layer's contents, glyph bitmaps), to learn
 * whether its owner can still write to it, and sends nothing when the
 * query fails ("failed to query region"): Setup Assistant's country list
 * had its rows, 257 of them, and showed none.
 *
 * What a FreeBSD map has no like of is left zero: the user tag, the
 * reusable and swapped-out page counts. The resident count is the
 * object's, at most the entry's size, not a count over the entry's range.
 * There are no submaps (the shared region is mapped entry by entry), so
 * the nesting depth that goes back is always 0.
 *
 * The layouts are spelled out here with fixed-width fields: FreeBSD's
 * vm_prot_t is a u_char, Mach's an int (see mach_vm_remap).
 */
#define	MACH_REGION_BASIC_INFO_64	9
#define	MACH_REGION_BASIC_INFO		10
#define	MACH_REGION_EXTENDED_INFO_OLD	11
#define	MACH_REGION_TOP_INFO		12
#define	MACH_REGION_EXTENDED_INFO	13

#define	MACH_SM_COW		1
#define	MACH_SM_PRIVATE		2
#define	MACH_SM_EMPTY		3
#define	MACH_SM_SHARED		4
#define	MACH_SM_TRUESHARED	5

#pragma pack(push, 4)
struct mach_region_basic_info_64 {
	int32_t		protection;
	int32_t		max_protection;
	uint32_t	inheritance;
	uint32_t	shared;
	uint32_t	reserved;
	uint64_t	offset;
	int32_t		behavior;
	uint16_t	user_wired_count;
};

struct mach_region_basic_info {
	int32_t		protection;
	int32_t		max_protection;
	uint32_t	inheritance;
	uint32_t	shared;
	uint32_t	reserved;
	uint32_t	offset;
	int32_t		behavior;
	uint16_t	user_wired_count;
};

struct mach_region_extended_info {
	int32_t		protection;
	uint32_t	user_tag;
	uint32_t	pages_resident;
	uint32_t	pages_shared_now_private;
	uint32_t	pages_swapped_out;
	uint32_t	pages_dirtied;
	uint32_t	ref_count;
	uint16_t	shadow_depth;
	uint8_t		external_pager;
	uint8_t		share_mode;
	uint32_t	pages_reusable;		/* not in the old flavor */
};

struct mach_region_top_info {
	uint32_t	obj_id;
	uint32_t	ref_count;
	uint32_t	private_pages_resident;
	uint32_t	shared_pages_resident;
	uint8_t		share_mode;
};

struct mach_region_submap_info_64 {
	int32_t		protection;
	int32_t		max_protection;
	uint32_t	inheritance;
	uint64_t	offset;
	uint32_t	user_tag;
	uint32_t	pages_resident;
	uint32_t	pages_shared_now_private;
	uint32_t	pages_swapped_out;
	uint32_t	pages_dirtied;
	uint32_t	ref_count;
	uint16_t	shadow_depth;
	uint8_t		external_pager;
	uint8_t		share_mode;
	uint32_t	is_submap;
	int32_t		behavior;
	uint32_t	object_id;
	uint16_t	user_wired_count;
	uint16_t	flags;
	uint32_t	pages_reusable;		/* version 1 */
	uint64_t	object_id_full;		/* version 2 */
};

struct mach_region_submap_short_info_64 {
	int32_t		protection;
	int32_t		max_protection;
	uint32_t	inheritance;
	uint64_t	offset;
	uint32_t	user_tag;
	uint32_t	ref_count;
	uint16_t	shadow_depth;
	uint8_t		external_pager;
	uint8_t		share_mode;
	uint32_t	is_submap;
	int32_t		behavior;
	uint32_t	object_id;
	uint16_t	user_wired_count;
	uint16_t	flags;
};
#pragma pack(pop)

#define	MACH_REGION_COUNT(type)						\
	((mach_msg_type_number_t)(sizeof(type) / sizeof(natural_t)))

CTASSERT(MACH_REGION_COUNT(struct mach_region_basic_info_64) == 9);
CTASSERT(MACH_REGION_COUNT(struct mach_region_basic_info) == 8);
CTASSERT(MACH_REGION_COUNT(struct mach_region_extended_info) == 9);
CTASSERT(MACH_REGION_COUNT(struct mach_region_top_info) == 5);
CTASSERT(MACH_REGION_COUNT(struct mach_region_submap_info_64) == 19);
CTASSERT(MACH_REGION_COUNT(struct mach_region_submap_short_info_64) == 12);

/* What the flavors are made of. */
struct mach_region {
	vm_offset_t	start, end;
	vm_ooffset_t	offset;
	int		prot, maxprot, behavior;
	u_int		inherit, wired;
	u_int		resident, refs, shadow_depth, object_id;
	bool		shared, external;
	u_char		share_mode;
};

/*
 * A name for an object that tells two of them apart and says nothing of
 * where the kernel keeps them.
 */
static uint32_t
mach_region_object_id(vm_object_t obj)
{
	static u_int seed;
	uintptr_t p = (uintptr_t)obj;
	uint32_t k[2] = { (uint32_t)p, (uint32_t)((uint64_t)p >> 32) };

	if (seed == 0)
		atomic_cmpset_int(&seed, 0, arc4random() | 1);
	return (jenkins_hash32(k, nitems(k), seed));
}

static kern_return_t
mach_region_lookup(vm_map_t map, vm_offset_t addr, struct mach_region *r)
{
	vm_map_entry_t entry;
	vm_object_t obj, lobj, tobj;

	memset(r, 0, sizeof(*r));
	vm_map_lock_read(map);
	if (!vm_map_lookup_entry(map, addr, &entry)) {
		/* in a hole: the entry before it came back */
		entry = vm_map_entry_succ(entry);
		if (entry == &map->header) {
			vm_map_unlock_read(map);
			return (KERN_INVALID_ADDRESS);
		}
	}
	r->start = entry->start;
	r->end = entry->end;
	r->offset = entry->offset;
	r->prot = entry->protection & VM_PROT_ALL;
	r->maxprot = entry->max_protection & VM_PROT_ALL;
	r->inherit = entry->inheritance;
	r->wired = MIN(entry->wired_count, USHRT_MAX);
	switch (entry->eflags & MAP_ENTRY_BEHAV_MASK) {
	case MAP_ENTRY_BEHAV_SEQUENTIAL:
		r->behavior = VM_BEHAVIOR_SEQUENTIAL;
		break;
	case MAP_ENTRY_BEHAV_RANDOM:
		r->behavior = VM_BEHAVIOR_RANDOM;
		break;
	default:
		r->behavior = VM_BEHAVIOR_DEFAULT;
	}
	r->share_mode = MACH_SM_EMPTY;
	obj = (entry->eflags & MAP_ENTRY_IS_SUB_MAP) != 0 ? NULL :
	    entry->object.vm_object;
	if (obj != NULL) {
		VM_OBJECT_RLOCK(obj);
		r->refs = obj->ref_count;
		r->resident = MIN(obj->resident_page_count,
		    atop(entry->end - entry->start));
		r->external = (obj->flags & OBJ_ANON) == 0;
		r->object_id = mach_region_object_id(obj);
		for (lobj = tobj = obj; tobj != NULL;
		    tobj = tobj->backing_object) {
			if (tobj != obj) {
				VM_OBJECT_RLOCK(tobj);
				r->shadow_depth++;
			}
			if (lobj != obj)
				VM_OBJECT_RUNLOCK(lobj);
			lobj = tobj;
		}
		if (lobj != obj)
			VM_OBJECT_RUNLOCK(lobj);
		VM_OBJECT_RUNLOCK(obj);
		/*
		 * The object's reference count doesn't tell: neighboring
		 * anonymous entries of one map share an object here. Memory
		 * is shared when the entry is inherited shared, or maps an
		 * object that isn't anonymous (a file, a named memory
		 * entry) without copy-on-write.
		 */
		if ((entry->eflags & MAP_ENTRY_NEEDS_COPY) != 0 ||
		    ((entry->eflags & MAP_ENTRY_COW) != 0 &&
		    r->shadow_depth != 0))
			r->share_mode = MACH_SM_COW;
		else if (entry->inheritance == VM_INHERIT_SHARE ||
		    (r->external && (entry->eflags & MAP_ENTRY_COW) == 0))
			r->share_mode = MACH_SM_TRUESHARED;
		else
			r->share_mode = MACH_SM_PRIVATE;
		r->shared = r->share_mode == MACH_SM_TRUESHARED;
	}
	vm_map_unlock_read(map);
	return (KERN_SUCCESS);
}

int
mach_vm_region(
	vm_map_t target_task,
	mach_vm_address_t *address,
	mach_vm_size_t *size,
	vm_region_flavor_t flavor,
	vm_region_info_t info,
	mach_msg_type_number_t *infoCnt,
	mach_port_t *object_name
	)
{
	struct mach_region r;
	mach_msg_type_number_t count;
	kern_return_t kr;

	if (target_task == NULL)
		return (KERN_INVALID_ARGUMENT);
	switch (flavor) {
	case MACH_REGION_BASIC_INFO_64:
		count = MACH_REGION_COUNT(struct mach_region_basic_info_64);
		break;
	case MACH_REGION_BASIC_INFO:
		count = MACH_REGION_COUNT(struct mach_region_basic_info);
		break;
	case MACH_REGION_EXTENDED_INFO:
		count = MACH_REGION_COUNT(struct mach_region_extended_info);
		break;
	case MACH_REGION_EXTENDED_INFO_OLD:
		count = MACH_REGION_COUNT(struct mach_region_extended_info) -
		    1;
		break;
	case MACH_REGION_TOP_INFO:
		count = MACH_REGION_COUNT(struct mach_region_top_info);
		break;
	default:
		return (KERN_INVALID_ARGUMENT);
	}
	if (*infoCnt < count)
		return (KERN_INVALID_ARGUMENT);
	kr = mach_region_lookup(target_task, *address, &r);
	if (kr != KERN_SUCCESS)
		return (kr);

	switch (flavor) {
	case MACH_REGION_BASIC_INFO_64: {
		struct mach_region_basic_info_64 b = {
			.protection = r.prot,
			.max_protection = r.maxprot,
			.inheritance = r.inherit,
			.shared = r.shared,
			.offset = r.offset,
			.behavior = r.behavior,
			.user_wired_count = r.wired,
		};

		memcpy(info, &b, sizeof(b));
		break;
	}
	case MACH_REGION_BASIC_INFO: {
		struct mach_region_basic_info b = {
			.protection = r.prot,
			.max_protection = r.maxprot,
			.inheritance = r.inherit,
			.shared = r.shared,
			.offset = (uint32_t)r.offset,
			.behavior = r.behavior,
			.user_wired_count = r.wired,
		};

		memcpy(info, &b, sizeof(b));
		break;
	}
	case MACH_REGION_EXTENDED_INFO:
	case MACH_REGION_EXTENDED_INFO_OLD: {
		struct mach_region_extended_info e = {
			.protection = r.prot,
			.pages_resident = r.resident,
			.ref_count = r.refs,
			.shadow_depth = r.shadow_depth,
			.external_pager = r.external,
			.share_mode = r.share_mode,
		};

		memcpy(info, &e, count * sizeof(natural_t));
		break;
	}
	case MACH_REGION_TOP_INFO: {
		struct mach_region_top_info t = {
			.obj_id = r.object_id,
			.ref_count = r.refs,
			.share_mode = r.share_mode,
		};

		if (r.share_mode == MACH_SM_PRIVATE ||
		    r.share_mode == MACH_SM_COW)
			t.private_pages_resident = r.resident;
		else
			t.shared_pages_resident = r.resident;
		memcpy(info, &t, sizeof(t));
		break;
	}
	}
	*infoCnt = count;
	*address = r.start;
	*size = r.end - r.start;
	*object_name = MACH_PORT_NULL;	/* as xnu: no name for the object */
	return (KERN_SUCCESS);
}

int
mach_vm_region_info(
	vm_map_t task,
	vm_address_t address,
	vm_info_region_t *region,
	vm_info_object_array_t *objects,
	mach_msg_type_number_t *objectsCnt
)
{
	return (KERN_NOT_SUPPORTED);
}

int
mach_vm_region_info_64(
	vm_map_t task,
	vm_address_t address,
	vm_info_region_64_t *region,
	vm_info_object_array_t *objects,
	mach_msg_type_number_t *objectsCnt
)
{
	return (KERN_NOT_SUPPORTED);
}

int
mach_vm_region_recurse(
	vm_map_t target_task,
	mach_vm_address_t *address,
	mach_vm_size_t *size,
	natural_t *nesting_depth,
	vm_region_recurse_info_t info,
	mach_msg_type_number_t *infoCnt
	)
{
	struct mach_region r;
	struct mach_region_submap_info_64 s;
	mach_msg_type_number_t count, v0;
	kern_return_t kr;

	if (target_task == NULL)
		return (KERN_INVALID_ARGUMENT);
	/*
	 * The count names the form: the short one, or the full one in its
	 * first version (without the last two fields), second or third.
	 */
	v0 = MACH_REGION_COUNT(struct mach_region_submap_info_64) - 3;
	count = *infoCnt;
	if (count < MACH_REGION_COUNT(struct mach_region_submap_short_info_64))
		return (KERN_INVALID_ARGUMENT);
	kr = mach_region_lookup(target_task, *address, &r);
	if (kr != KERN_SUCCESS)
		return (kr);

	if (count < v0) {
		struct mach_region_submap_short_info_64 sh = {
			.protection = r.prot,
			.max_protection = r.maxprot,
			.inheritance = r.inherit,
			.offset = r.offset,
			.ref_count = r.refs,
			.shadow_depth = r.shadow_depth,
			.external_pager = r.external,
			.share_mode = r.share_mode,
			.behavior = r.behavior,
			.object_id = r.object_id,
			.user_wired_count = r.wired,
		};

		count = MACH_REGION_COUNT(sh);
		memcpy(info, &sh, sizeof(sh));
	} else {
		s = (struct mach_region_submap_info_64){
			.protection = r.prot,
			.max_protection = r.maxprot,
			.inheritance = r.inherit,
			.offset = r.offset,
			.pages_resident = r.resident,
			.ref_count = r.refs,
			.shadow_depth = r.shadow_depth,
			.external_pager = r.external,
			.share_mode = r.share_mode,
			.behavior = r.behavior,
			.object_id = r.object_id,
			.user_wired_count = r.wired,
			.object_id_full = r.object_id,
		};
		if (count >= MACH_REGION_COUNT(s))
			count = MACH_REGION_COUNT(s);
		else if (count > v0)
			count = v0 + 1;
		memcpy(info, &s, count * sizeof(natural_t));
	}
	*infoCnt = count;
	*nesting_depth = 0;
	*address = r.start;
	*size = r.end - r.start;
	return (KERN_SUCCESS);
}

int
mach_vm_mapped_pages_info(
	vm_map_t task,
	page_address_array_t *pages,
	mach_msg_type_number_t *pagesCnt
)
{
	return (KERN_NOT_SUPPORTED);
}

/*
 * mach_vm_remap (xnu's vm_map_remap): SIZE bytes at SRC_ADDRESS in
 * SRC_TASK's map, mapped into TARGET_TASK's at *TARGET_ADDRESS (FIXED; with
 * OVERWRITE, over what's there) or anywhere (ANYWHERE, aligned to MASK).
 * COPY: a copy; else the same memory, shared. The new mapping has the
 * source's protections, given back in CUR_PROTECTION and MAX_PROTECTION
 * (the lowest over the range), and INHERITANCE.
 *
 * libobjc's block trampolines (imp_implementationWithBlock) remap its
 * trampoline code page next to a data page with this, and abort without it
 * ("vm_remap trampolines failed (46)": KERN_NOT_SUPPORTED, from the stub
 * this was): loginwindow's pre-login banner and several daemons did.
 *
 * Each source map entry in the range is one piece:
 *  - a copy of memory the source can't change in place (not writable, or
 *    held copy-on-write already: the shared cache's code, private file
 *    mappings) maps the source's object copy-on-write;
 *  - a copy of writable memory the source owns is new memory with the
 *    bytes copied in (the calling task's own memory only);
 *  - sharing maps the source's object itself, as fork(2) shares an entry
 *    (VM_INHERIT_SHARE): untouched memory gets an object first, and the
 *    entry's swap charge moves to the object. Sharing memory the source
 *    holds copy-on-write would need a shadow object first, with its charge:
 *    not done (KERN_NOT_SUPPORTED, logged).
 * Submaps aren't handled. (vm_remap, vm_map.defs's, comes here too: see
 * below.)
 *
 * The protections go back as Mach's vm_prot_t, an int in the message:
 * FreeBSD's vm_prot_t is a u_char, and with it the reply's two fields were
 * bytes, the reply 54 bytes, and the client's check failed (MIG_TYPE_ERROR).
 */
#define	REMAP_MAX_PIECES	32

struct mach_remap_piece {
	vm_object_t	obj;		/* referenced; NULL: zero, or bytes */
	vm_ooffset_t	off;
	vm_offset_t	src;		/* the source address (bytes) */
	vm_size_t	len;
	vm_prot_t	prot, maxprot;
	bool		bytes;		/* the bytes copied in */
};

static kern_return_t
mach_remap_pieces(vm_map_t map, vm_offset_t start, vm_offset_t end,
    boolean_t copy, struct mach_remap_piece *p, int *np)
{
	vm_map_entry_t entry;
	vm_object_t obj;
	vm_offset_t a;
	kern_return_t kr = KERN_SUCCESS;
	int n = 0;

	vm_map_lock(map);
	if (!vm_map_lookup_entry(map, start, &entry)) {
		vm_map_unlock(map);
		return (KERN_INVALID_ADDRESS);
	}
	for (a = start; a < end; entry = vm_map_entry_succ(entry)) {
		if (entry == &map->header || entry->start > a) {
			kr = KERN_INVALID_ADDRESS;	/* a hole */
			break;
		}
		if ((entry->eflags & MAP_ENTRY_IS_SUB_MAP) != 0) {
			kr = KERN_NOT_SUPPORTED;
			break;
		}
		if (n == REMAP_MAX_PIECES) {
			kr = KERN_RESOURCE_SHORTAGE;
			break;
		}
		p[n] = (struct mach_remap_piece){ .src = a,
		    .len = MIN(entry->end, end) - a,
		    .prot = entry->protection,
		    .maxprot = entry->max_protection };
		obj = entry->object.vm_object;
		if (copy) {
			if (obj != NULL &&
			    (entry->protection & VM_PROT_WRITE) != 0 &&
			    (entry->eflags & MAP_ENTRY_NEEDS_COPY) == 0) {
				p[n].bytes = true;
			} else if (obj != NULL) {
				vm_object_reference(obj);
				p[n].obj = obj;
				p[n].off = entry->offset + (a - entry->start);
			}
			/* else untouched, zero: zero memory */
		} else {
			if ((entry->eflags & MAP_ENTRY_NEEDS_COPY) != 0) {
				printf("mach: vm_remap: pid %d shares "
				    "copy-on-write memory at %#lx: not "
				    "supported\n", curproc->p_pid, (u_long)a);
				kr = KERN_NOT_SUPPORTED;
				break;
			}
			if (obj == NULL) {
				/* vm_map_entry_back, as a fault makes it */
				obj = vm_object_allocate_anon(atop(entry->end -
				    entry->start), NULL, entry->cred);
				entry->object.vm_object = obj;
				entry->offset = 0;
				entry->cred = NULL;
			} else {
				/* as vmspace_fork's VM_INHERIT_SHARE */
				VM_OBJECT_WLOCK(obj);
				vm_object_clear_flag(obj, OBJ_ONEMAPPING);
				if (entry->cred != NULL && obj->cred == NULL) {
					obj->cred = entry->cred;
					entry->cred = NULL;
				}
				VM_OBJECT_WUNLOCK(obj);
			}
			vm_object_reference(obj);
			p[n].obj = obj;
			p[n].off = entry->offset + (a - entry->start);
		}
		a += p[n].len;
		n++;
	}
	vm_map_unlock(map);
	*np = n;
	return (kr);
}

int
mach_vm_remap(
	vm_map_t target_task,
	mach_vm_address_t *target_address,
	mach_vm_size_t size,
	mach_vm_offset_t mask,
	int flags,
	vm_map_t src_task,
	mach_vm_address_t src_address,
	boolean_t copy,
	int *cur_protection,		/* Mach's vm_prot_t, an int */
	int *max_protection,
	vm_inherit_t inheritance
	)
{
	struct mach_remap_piece *p;
	vm_map_t own = &curproc->p_vmspace->vm_map;
	vm_offset_t start, end, addr, a;
	vm_prot_t cur = VM_PROT_ALL, max = VM_PROT_ALL;
	kern_return_t kr;
	int i, n = 0, rv, cow, excl;
	char *buf;

	if (target_task == VM_MAP_NULL || src_task == VM_MAP_NULL)
		return (KERN_INVALID_ARGUMENT);
	if (size == 0 || src_address + size < src_address ||
	    inheritance > VM_INHERIT_DONATE_COPY)
		return (KERN_INVALID_ARGUMENT);
	if (inheritance == VM_INHERIT_DONATE_COPY)
		inheritance = VM_INHERIT_COPY;
	start = trunc_page(src_address);
	end = round_page(src_address + size);

	p = malloc(sizeof(*p) * REMAP_MAX_PIECES, M_TEMP, M_WAITOK | M_ZERO);
	kr = mach_remap_pieces(src_task, start, end, copy, p, &n);
	if (kr != KERN_SUCCESS)
		goto release;
	for (i = 0; i < n; i++) {
		if (p[i].bytes && (src_task != own || target_task != own)) {
			kr = KERN_NOT_SUPPORTED;	/* another task's */
			goto release;
		}
		cur &= p[i].prot;
		max &= p[i].maxprot;
	}

	/* where: room found first (ANYWHERE), or FIXED */
	if ((flags & VM_FLAGS_ANYWHERE) != 0) {
		addr = 0;
		rv = vm_map_find(target_task, NULL, 0, &addr, end - start, 0,
		    mask != 0 && (mask & (mask + 1)) == 0 && mask + 1 > PAGE_SIZE ?
		    VMFS_ALIGNED_SPACE(flsll(mask)) : VMFS_ANY_SPACE,
		    VM_PROT_NONE, VM_PROT_NONE, 0);
		if (rv != KERN_SUCCESS) {
			kr = KERN_NO_SPACE;
			goto release;
		}
		excl = 0;		/* our placeholder, replaced */
	} else {
		addr = trunc_page(*target_address);
		if (addr == 0 || addr < vm_map_min(target_task) ||
		    addr + (end - start) > vm_map_max(target_task)) {
			kr = KERN_INVALID_ADDRESS;
			goto release;
		}
		excl = (flags & VM_FLAGS_OVERWRITE) != 0 ? 0 : MAP_CHECK_EXCL;
	}

	for (i = 0, a = addr; i < n; a += p[i].len, i++) {
		cow = p[i].obj != NULL && copy ? MAP_COPY_ON_WRITE : 0;
		rv = vm_map_fixed(target_task, p[i].obj, p[i].off, a, p[i].len,
		    p[i].bytes ? VM_PROT_READ | VM_PROT_WRITE : p[i].prot,
		    p[i].bytes ? VM_PROT_ALL : p[i].maxprot, cow | excl);
		if (rv != KERN_SUCCESS) {
			(void)vm_map_remove(target_task, addr,
			    (flags & VM_FLAGS_ANYWHERE) != 0 ?
			    addr + (end - start) : a);
			kr = rv == KERN_NO_SPACE ? KERN_NO_SPACE :
			    KERN_INVALID_ADDRESS;
			goto release;
		}
		p[i].obj = NULL;	/* the mapping holds the reference */
		if (p[i].bytes) {
			/* the calling task's own memory, a page at a time */
			buf = malloc(PAGE_SIZE, M_TEMP, M_WAITOK);
			for (vm_size_t o = 0; o < p[i].len; o += PAGE_SIZE) {
				if (copyin((void *)(p[i].src + o), buf,
				    PAGE_SIZE) != 0 ||
				    copyout(buf, (void *)(a + o),
				    PAGE_SIZE) != 0) {
					free(buf, M_TEMP);
					(void)vm_map_remove(target_task, addr,
					    (flags & VM_FLAGS_ANYWHERE) != 0 ?
					    addr + (end - start) : a + p[i].len);
					kr = KERN_INVALID_ADDRESS;
					goto release;
				}
			}
			free(buf, M_TEMP);
			(void)vm_map_protect(target_task, a, a + p[i].len,
			    p[i].prot, p[i].maxprot,
			    VM_MAP_PROTECT_SET_PROT | VM_MAP_PROTECT_SET_MAXPROT);
		}
	}
	(void)vm_map_inherit(target_task, addr, addr + (end - start),
	    inheritance);
	*target_address = addr + ((flags & VM_FLAGS_RETURN_DATA_ADDR) != 0 ?
	    src_address - start : 0);
	*cur_protection = cur;
	*max_protection = max;
	kr = KERN_SUCCESS;
release:
	for (i = 0; i < n; i++)
		if (p[i].obj != NULL)
			vm_object_deallocate(p[i].obj);
	free(p, M_TEMP);
	return (kr);
}

/* vm_remap (vm_map.defs, vm_map_server.c): with vm_address_t addresses. */
int
vm_remap(vm_map_t target_task, vm_address_t *target_address, vm_size_t size,
    vm_address_t mask, int flags, vm_map_t src_task, vm_address_t src_address,
    boolean_t copy, int *cur_protection, int *max_protection,
    vm_inherit_t inheritance)
{
	mach_vm_address_t a = *target_address;
	int kr;

	kr = mach_vm_remap(target_task, &a, size, mask, flags, src_task,
	    src_address, copy, cur_protection, max_protection, inheritance);
	if (kr == KERN_SUCCESS)
		*target_address = a;
	return (kr);
}

int
mach_vm_wire(
	host_priv_t host_priv,
	vm_map_t task,
	mach_vm_address_t address,
	mach_vm_size_t size,
	vm_prot_t desired_access
)
{
	return (KERN_NOT_SUPPORTED);
}

int
mach_vm_wire_32(
	host_priv_t host_priv,
	vm_map_t task,
	vm_address_t address,
	vm_size_t size,
	vm_prot_t desired_access
)
{
	return (KERN_NOT_SUPPORTED);
}

int
task_wire(vm_map_t target_task, boolean_t must_wire)
{

	return (KERN_NOT_SUPPORTED);
}

int
vm_allocate_cpm
(
	host_priv_t host_priv,
	vm_map_t task,
	vm_address_t *address,
	vm_size_t size,
	int flags
)
{

	return (KERN_NOT_SUPPORTED);
}
