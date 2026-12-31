/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Named memory entries, as xnu's osfmk/vm/vm_memory_entry.c: a send right
 * (an IKOT_NAMED_ENTRY kobject) to a range of memory, made with
 * mach_make_memory_entry_64() and mapped, in any task that holds the right,
 * with mach_vm_map().  libdispatch makes one for every dispatch_data it
 * sends through XPC as shared memory (MAP_MEM_VM_COPY), and aborts when it
 * can't ("Unable to make memory port").
 *
 * An entry here is a FreeBSD VM object, referenced, with the offset in it
 * where the entry starts, the size and the protections it allows:
 *
 *  - MAP_MEM_NAMED_CREATE: a new anonymous (swap-backed) object of the size.
 *  - MAP_MEM_VM_COPY: the range's own object, held copy-on-write on both
 *    sides, when the range can't be written in place (mach_vm_cow_source);
 *    each mapping of the entry is then a copy, as all of xnu's are.  Else a
 *    new anonymous object holding a copy of the range, made now (xnu makes a
 *    copy-on-write vm_map_copy; the contents seen are the same).
 *  - MAP_MEM_VM_SHARE, or no flag: the object behind the range, shared.
 *    The range has to lie in one map entry (xnu builds a submap or a copy
 *    for a range over several); a pending copy-on-write is resolved first
 *    when write access is asked for, as xnu.
 *  - a parent entry: a part of it, sharing its object.
 *  - MAP_MEM_ONLY (caching mode only): nothing to do here.
 *
 * mach_vm_map() of an entry maps its object shared, or copy-on-write with
 * copy TRUE; cur and max protection must lie within the entry's, else
 * KERN_INVALID_RIGHT (xnu vm_map_enter_mem_object).  The entry lives while
 * its port has send rights (the no-senders notification ends it) or a
 * mapping call holds it; each mapping holds its own object reference.
 *
 * Not here: purgeable objects (MAP_MEM_PURGABLE is accepted, the object
 * is an ordinary one), caching modes, ledger tags and ownership, and
 * mach_memory_entry_purgable_control / _ownership / _access_tracking.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/mutex.h>
#include <sys/proc.h>
#include <sys/rwlock.h>
#include <sys/ucred.h>

#include <vm/vm.h>
#include <vm/vm_param.h>
#include <vm/pmap.h>
#include <vm/vm_extern.h>
#include <vm/vm_map.h>
#include <vm/vm_object.h>
#include <vm/vm_page.h>
#include <vm/vm_pager.h>

#include <sys/mach/mach_types.h>
#include <sys/mach/kern_return.h>
#include <sys/mach/notify.h>
#include <sys/mach/vm_statistics.h>
#include <sys/mach/memory_object_types.h>
#include <sys/mach/ipc/ipc_port.h>
#include <sys/mach/ipc/ipc_object.h>
#include <sys/mach/ipc/ipc_space.h>
#include <sys/mach/ipc_kobject.h>
#include <sys/mach/mach_vm.h>

static MALLOC_DEFINE(M_MACH_MEMENTRY, "mach_mem_entry",
    "Mach named memory entries");

/* osfmk/mach/memory_object_types.h */
#ifndef MAP_MEM_ONLY
#define	MAP_MEM_ONLY		0x010000
#define	MAP_MEM_NAMED_CREATE	0x020000
#define	MAP_MEM_USE_DATA_ADDR	0x100000
#define	MAP_MEM_VM_COPY		0x200000
#define	MAP_MEM_VM_SHARE	0x400000
#endif

/* xnu's VM_PROT_IS_MASK: the protections are a mask, not a demand */
#define	MEMENTRY_PROT_IS_MASK	0x40

struct mach_mem_entry {
	vm_object_t	obj;		/* referenced */
	vm_ooffset_t	offset;		/* where the entry starts in obj */
	vm_size_t	size;		/* page multiple */
	vm_size_t	data_offset;	/* MAP_MEM_USE_DATA_ADDR's in-page offset */
	vm_prot_t	prot;
	bool		is_copy;	/* MAP_MEM_VM_COPY: no parent of others */
	bool		cow;		/* obj is the source's: never written */
	ipc_port_t	port;
	u_int		refs;
};

static void
mementry_reference(struct mach_mem_entry *me)
{

	atomic_add_int(&me->refs, 1);
}

static void
mementry_release(struct mach_mem_entry *me)
{
	ipc_port_t port;

	if (atomic_fetchadd_int(&me->refs, -1) != 1)
		return;
	port = me->port;
	if (IP_VALID(port)) {
		ipc_kobject_set(port, IKO_NULL, IKOT_NONE);
		ipc_port_dealloc_kernel(port);
	}
	vm_object_deallocate(me->obj);
	free(me, M_MACH_MEMENTRY);
}

/*
 * A new entry for obj (its reference passes to the entry), and its port
 * with a naked send right in *handlep.  The entry's first reference
 * belongs to the port's send rights: the no-senders notification drops it.
 */
static void
mementry_make(vm_object_t obj, vm_ooffset_t offset, vm_size_t size,
    vm_size_t data_offset, vm_prot_t prot, bool is_copy, bool cow,
    ipc_port_t *handlep)
{
	struct mach_mem_entry *me;
	ipc_port_t port, notify, previous;

	me = malloc(sizeof(*me), M_MACH_MEMENTRY, M_WAITOK | M_ZERO);
	me->obj = obj;
	me->offset = offset;
	me->size = size;
	me->data_offset = data_offset;
	me->prot = prot;
	me->is_copy = is_copy;
	me->cow = cow;
	me->refs = 1;
	port = ipc_port_alloc_kernel();
	ipc_kobject_set(port, (ipc_kobject_t)me, IKOT_NAMED_ENTRY);
	me->port = port;

	*handlep = ipc_port_make_send(port);
	notify = ipc_port_make_sonce(port);
	ip_lock(port);
	ipc_port_nsrequest(port, port->ip_mscount, notify, &previous);
	/* port unlocked; previous is IP_NULL for a new port */
}

/* The entry a send right names, referenced, or NULL. */
static struct mach_mem_entry *
mementry_from_port(ipc_port_t port)
{
	struct mach_mem_entry *me = NULL;

	if (!IP_VALID(port))
		return (NULL);
	ip_lock(port);
	if (ip_active(port) && ip_kotype(port) == IKOT_NAMED_ENTRY) {
		me = (struct mach_mem_entry *)port->ip_kobject;
		mementry_reference(me);
	}
	ip_unlock(port);
	return (me);
}

/* No-senders on an entry's port: the send rights' reference goes. */
boolean_t	mach_memory_entry_notify(mach_msg_header_t *msg);

boolean_t
mach_memory_entry_notify(mach_msg_header_t *msg)
{
	ipc_port_t port = (ipc_port_t)msg->msgh_remote_port;
	struct mach_mem_entry *me;

	if (msg->msgh_id != MACH_NOTIFY_NO_SENDERS)
		return (FALSE);
	ip_lock(port);
	if (!ip_active(port) || ip_kotype(port) != IKOT_NAMED_ENTRY) {
		ip_unlock(port);
		return (TRUE);
	}
	me = (struct mach_mem_entry *)port->ip_kobject;
	ip_unlock(port);
	mementry_release(me);
	return (TRUE);
}

/* A new anonymous object of size bytes, charged to the caller's swap. */
static vm_object_t
mementry_anon_object(vm_size_t size)
{

	return (vm_pager_allocate(OBJT_SWAP, NULL, size, VM_PROT_DEFAULT, 0,
	    curthread->td_ucred));
}

/*
 * Copy [start, start + size) of map into the start of obj (a new anonymous
 * object): page by page, the source held through vm_fault, the copy made
 * through the direct map into a page grabbed in obj.
 */
#define	MEMENTRY_COPY_BATCH	32

static kern_return_t
mementry_copy_range(vm_map_t map, vm_offset_t start, vm_size_t size,
    vm_object_t obj)
{
	vm_page_t src[MEMENTRY_COPY_BATCH], dst;
	vm_pindex_t pi = 0;
	vm_size_t done, len;
	int i, n;

	for (done = 0; done < size; done += len) {
		len = MIN(size - done, MEMENTRY_COPY_BATCH * PAGE_SIZE);
		n = vm_fault_quick_hold_pages(map, start + done, len,
		    VM_PROT_READ, src, MEMENTRY_COPY_BATCH);
		if (n < 0)
			return (KERN_INVALID_ADDRESS);
		VM_OBJECT_WLOCK(obj);
		for (i = 0; i < n; i++, pi++) {
			dst = vm_page_grab(obj, pi, VM_ALLOC_NORMAL);
			pmap_copy_page(src[i], dst);
			vm_page_valid(dst);
			vm_page_dirty(dst);
			/* On a queue, or it could never be paged out. */
			vm_page_activate(dst);
			vm_page_xunbusy(dst);
		}
		VM_OBJECT_WUNLOCK(obj);
		vm_page_unhold_pages(src, n);
	}
	return (KERN_SUCCESS);
}

/*
 * The object behind [start, start + size) of map, referenced, and the
 * offset of start in it.  The range must lie in one map entry.
 */
static kern_return_t
mementry_share_range(vm_map_t map, vm_offset_t start, vm_size_t size,
    vm_prot_t *protp, bool mask, vm_object_t *objp, vm_ooffset_t *offp)
{
	vm_map_t lmap = map;
	vm_map_entry_t entry;
	vm_object_t obj;
	vm_pindex_t pindex;
	vm_prot_t prot, fault;
	boolean_t wired;
	int rv;

	fault = *protp & (VM_PROT_READ | VM_PROT_WRITE);
	if (fault == 0)
		fault = VM_PROT_READ;
	rv = vm_map_lookup(&lmap, start, fault, &entry, &obj, &pindex, &prot,
	    &wired);
	if (rv != KERN_SUCCESS && mask && (fault & VM_PROT_WRITE)) {
		/* a mask: settle for reading */
		fault = VM_PROT_READ;
		rv = vm_map_lookup(&lmap, start, fault, &entry, &obj, &pindex,
		    &prot, &wired);
	}
	if (rv != KERN_SUCCESS)
		return (rv == KERN_PROTECTION_FAILURE ?
		    KERN_PROTECTION_FAILURE : KERN_INVALID_ADDRESS);
	if (start + size > entry->end || obj == NULL) {
		vm_map_lookup_done(lmap, entry);
		return (KERN_INVALID_ADDRESS);
	}
	if (*protp & ~entry->max_protection) {
		if (!mask) {
			vm_map_lookup_done(lmap, entry);
			return (KERN_PROTECTION_FAILURE);
		}
		*protp &= entry->max_protection;
	}
	vm_object_reference(obj);
	vm_map_lookup_done(lmap, entry);
	/* mapped more than once now: no one-mapping shortcuts on it */
	VM_OBJECT_WLOCK(obj);
	vm_object_clear_flag(obj, OBJ_ONEMAPPING);
	VM_OBJECT_WUNLOCK(obj);
	*objp = obj;
	*offp = IDX_TO_OFF(pindex);
	return (KERN_SUCCESS);
}

/*
 * mach_make_memory_entry_64 (mach_vm MIG 4817, _mach_make_memory_entry),
 * and the older mach_make_memory_entry: xnu's
 * mach_make_memory_entry_internal(), as above.
 */
kern_return_t
mach_memory_entry_make(vm_map_t map, memory_object_size_t *sizep,
    memory_object_offset_t offset, int32_t permission, ipc_port_t *handlep,
    ipc_port_t parent_handle)
{
	struct mach_mem_entry *parent;
	vm_object_t obj;
	vm_ooffset_t objoff;
	vm_offset_t start, end, data_offset;
	vm_prot_t prot;
	bool mask;
	kern_return_t kr;

	prot = permission & VM_PROT_ALL;
	mask = (permission & MEMENTRY_PROT_IS_MASK) != 0;
	parent = mementry_from_port(parent_handle);
	if (parent != NULL && parent->is_copy) {
		mementry_release(parent);
		return (KERN_INVALID_ARGUMENT);
	}
	if (permission & MAP_MEM_ONLY) {
		/* caching modes aren't kept: nothing to change */
		if (parent != NULL)
			mementry_release(parent);
		return (parent != NULL ? KERN_SUCCESS : KERN_INVALID_ARGUMENT);
	}

	if (permission & MAP_MEM_NAMED_CREATE) {
		if (parent != NULL)
			mementry_release(parent);
		end = round_page(*sizep);
		if (*sizep == 0 || end < *sizep)
			return (KERN_INVALID_ARGUMENT);
		if ((obj = mementry_anon_object(end)) == NULL)
			return (KERN_RESOURCE_SHORTAGE);
		mementry_make(obj, 0, end, 0, prot, false, false, handlep);
		*sizep = end;
		return (KERN_SUCCESS);
	}

	if (parent == NULL || (permission & (MAP_MEM_VM_COPY |
	    MAP_MEM_VM_SHARE)) != 0) {
		if (parent != NULL)
			mementry_release(parent);
		if (map == VM_MAP_NULL)
			return (KERN_INVALID_TASK);
		start = trunc_page(offset);
		end = round_page(offset + *sizep);
		if (*sizep == 0 || offset + *sizep < offset || end <= start ||
		    start < vm_map_min(map) || end > vm_map_max(map))
			return (KERN_INVALID_ARGUMENT);
		data_offset = (permission & MAP_MEM_USE_DATA_ADDR) ?
		    offset - start : 0;
		if ((permission & MAP_MEM_VM_COPY) != 0 &&
		    mach_vm_cow_source(map, start, end - start, &obj,
		    &objoff)) {
			mementry_make(obj, objoff, end - start, data_offset,
			    prot, true, true, handlep);
		} else if (permission & MAP_MEM_VM_COPY) {
			if ((obj = mementry_anon_object(end - start)) == NULL)
				return (KERN_RESOURCE_SHORTAGE);
			kr = mementry_copy_range(map, start, end - start, obj);
			if (kr != KERN_SUCCESS) {
				vm_object_deallocate(obj);
				return (kr);
			}
			mementry_make(obj, 0, end - start, data_offset, prot,
			    true, false, handlep);
		} else {
			kr = mementry_share_range(map, start, end - start,
			    &prot, mask, &obj, &objoff);
			if (kr != KERN_SUCCESS)
				return (kr);
			mementry_make(obj, objoff, end - start, data_offset,
			    prot, false, false, handlep);
		}
		*sizep = end - start - data_offset;
		return (KERN_SUCCESS);
	}

	/* a part of the parent: offset is relative to it */
	start = trunc_page(offset);
	end = round_page(offset + *sizep);
	if (*sizep == 0 || offset + *sizep < offset ||
	    end > parent->size) {
		mementry_release(parent);
		return (KERN_INVALID_ARGUMENT);
	}
	if (prot & ~parent->prot) {
		if (!mask) {
			mementry_release(parent);
			return (KERN_PROTECTION_FAILURE);
		}
		prot &= parent->prot;
	}
	data_offset = (permission & MAP_MEM_USE_DATA_ADDR) ? offset - start : 0;
	vm_object_reference(parent->obj);
	mementry_make(parent->obj, parent->offset + start, end - start,
	    data_offset, prot, false, false, handlep);
	mementry_release(parent);
	*sizep = end - start - data_offset;
	return (KERN_SUCCESS);
}

/*
 * mach_vm_map() of a named entry (a send right): xnu's
 * vm_map_enter_mem_object() for an entry backed by an object.
 *
 * Protections are Darwin's: VM_PROT_IS_MASK (0x40) in cur or max asks
 * for at most what the entry allows instead of exactly that, and on
 * arm64 execute implies read.  libxpc maps a large xpc_data it receives
 * (a read-only entry) as a copy with read-write | IS_MASK; refusing it
 * (KERN_INVALID_RIGHT) made every such message undecodable, and the
 * receiver dropped it (MTLCompilerService, WindowServer's shaders).
 * Only read, write and execute go on to FreeBSD's map, whose other
 * vm_prot_t bits mean something else.
 */
#define	D_VM_PROT_IS_MASK	0x40

kern_return_t
mach_memory_entry_map(vm_map_t map, mach_vm_address_t *address,
    mach_vm_size_t size, mach_vm_offset_t mask, int flags, ipc_port_t port,
    memory_object_offset_t offset, boolean_t copy, vm_prot_t cur,
    vm_prot_t max, vm_inherit_t inh)
{
	struct mach_mem_entry *me;
	vm_object_t obj;
	vm_ooffset_t objoff;
	memory_object_offset_t dstart;
	bool mask_cur, mask_max;
	int error;

	if ((me = mementry_from_port(port)) == NULL)
		return (KERN_INVALID_ARGUMENT);
	mask_cur = (cur & D_VM_PROT_IS_MASK) != 0;
	mask_max = (max & D_VM_PROT_IS_MASK) != 0;
	cur &= VM_PROT_ALL;
	max &= VM_PROT_ALL;
	if (cur & VM_PROT_EXECUTE)
		cur |= VM_PROT_READ;
	if (mask_max)
		max &= me->prot;
	if (mask_cur)
		cur &= me->prot;
	if ((me->prot & max) != max || (me->prot & cur) != cur) {
		mementry_release(me);
		return (KERN_INVALID_RIGHT);
	}
	/*
	 * With VM_FLAGS_RETURN_DATA_ADDR, offset and size are the data's: it
	 * starts data_offset (MAP_MEM_USE_DATA_ADDR's in-page offset) + offset
	 * into the entry, and the mapping is the pages from the one its first
	 * byte is on through the one its last byte is on (xnu's
	 * offset_in_mapping + size, rounded).  Mapping only round_page(size)
	 * left the data's tail on the page after the mapping, where the next
	 * mapping went: CoreAnimation's images that apps share with
	 * WindowServer start 0x940 into their first page, and WindowServer
	 * died (2026-12-17) when freeing one image (with its full size) took
	 * the first page of the image mapped after it, which VideoToolbox was
	 * reading for AppKit's window snapshots.
	 */
	if (flags & VM_FLAGS_RETURN_DATA_ADDR)
		dstart = me->data_offset + offset;
	else
		dstart = offset;
	if (dstart < offset) {
		mementry_release(me);
		return (KERN_INVALID_ARGUMENT);
	}
	if (size == 0)			/* xnu: the rest */
		size = me->size - ((flags & VM_FLAGS_RETURN_DATA_ADDR) ?
		    MIN(dstart, me->size) : trunc_page(dstart));
	if (dstart + size < dstart || round_page(dstart + size) > me->size ||
	    size == 0) {
		mementry_release(me);
		return (KERN_INVALID_ARGUMENT);
	}
	obj = me->obj;
	objoff = me->offset + trunc_page(dstart);
	vm_object_reference(obj);	/* the mapping's, on success */
	error = mach_vm_map_object(map, address, round_page(dstart + size) -
	    trunc_page(dstart), mask, flags, obj, objoff,
	    copy || me->cow ? MAP_COPY_ON_WRITE : 0, cur, max, inh);
	if (error != 0)
		vm_object_deallocate(obj);
	else if (flags & VM_FLAGS_RETURN_DATA_ADDR)
		*address += dstart & PAGE_MASK;
	mementry_release(me);
	if (error != 0)
		return (error == ENOMEM ? KERN_NO_SPACE :
		    KERN_INVALID_ARGUMENT);
	return (KERN_SUCCESS);
}
