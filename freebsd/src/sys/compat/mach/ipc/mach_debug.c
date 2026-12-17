/*
 * Copyright 1991-1998 by Open Software Foundation, Inc. 
 *              All Rights Reserved 
 *  
 * Permission to use, copy, modify, and distribute this software and 
 * its documentation for any purpose and without fee is hereby granted, 
 * provided that the above copyright notice appears in all copies and 
 * that both the copyright notice and this permission notice appear in 
 * supporting documentation. 
 *  
 * OSF DISCLAIMS ALL WARRANTIES WITH REGARD TO THIS SOFTWARE 
 * INCLUDING ALL IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS 
 * FOR A PARTICULAR PURPOSE. 
 *  
 * IN NO EVENT SHALL OSF BE LIABLE FOR ANY SPECIAL, INDIRECT, OR 
 * CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM 
 * LOSS OF USE, DATA OR PROFITS, WHETHER IN ACTION OF CONTRACT, 
 * NEGLIGENCE, OR OTHER TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION 
 * WITH THE USE OR PERFORMANCE OF THIS SOFTWARE. 
 */
/*
 * MkLinux
 */
/* CMU_HIST */
/*
 * Revision 2.5.5.1  92/03/03  16:18:59  jeffreyh
 * 	Eliminate keep_wired argument from vm_map_copyin().
 * 	[92/02/21  10:13:00  dlb]
 * 	Changes from TRUNK
 * 	[92/02/26  11:52:22  jeffreyh]
 * 
 * Revision 2.6  92/01/14  16:44:48  rpd
 * 	Changed host_ipc_hash_info, host_ipc_marequest_info,
 * 	and mach_port_space_info for CountInOut.
 * 	[92/01/14            rpd]
 * 	Added mach_port_kernel_object.
 * 	[91/12/14            rpd]
 * 
 * Revision 2.5  91/05/14  16:38:28  mrt
 * 	Correcting copyright
 * 
 * Revision 2.4  91/02/05  17:24:30  mrt
 * 	Changed to new Mach copyright
 * 	[91/02/01  15:52:50  mrt]
 * 
 * Revision 2.3  91/01/08  15:14:55  rpd
 * 	Changed ipc_info_bucket_t to hash_info_bucket_t.
 * 	[91/01/02            rpd]
 * 	Removed MACH_IPC_GENNOS.
 * 	[90/11/08            rpd]
 * 
 * Revision 2.2  90/06/02  14:52:15  rpd
 * 	Created for new IPC.
 * 	[90/03/26  21:05:22  rpd]
 * 
 */
/* CMU_ENDHIST */
/* 
 * Mach Operating System
 * Copyright (c) 1991,1990 Carnegie Mellon University
 * All Rights Reserved.
 * 
 * Permission to use, copy, modify and distribute this software and its
 * documentation is hereby granted, provided that both the copyright
 * notice and this permission notice appear in all copies of the
 * software, derivative works or modified versions, and any portions
 * thereof, and that both notices appear in supporting documentation.
 * 
 * CARNEGIE MELLON ALLOWS FREE USE OF THIS SOFTWARE IN ITS "AS IS"
 * CONDITION.  CARNEGIE MELLON DISCLAIMS ANY LIABILITY OF ANY KIND FOR
 * ANY DAMAGES WHATSOEVER RESULTING FROM THE USE OF THIS SOFTWARE.
 * 
 * Carnegie Mellon requests users of this software to return to
 * 
 *  Software Distribution Coordinator  or  Software.Distribution@CS.CMU.EDU
 *  School of Computer Science
 *  Carnegie Mellon University
 *  Pittsburgh PA 15213-3890
 * 
 * any improvements or extensions that they make and grant Carnegie Mellon
 * the rights to redistribute these changes.
 */
/*
 */
/*
 *	File:	ipc/mach_debug.c
 *	Author:	Rich Draves
 *	Date:	1989
 *
 *	Exported kernel calls.  See mach_debug/mach_debug.defs.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/malloc.h>
#include <sys/rwlock.h>
#include <sys/lock.h>
#include <sys/mutex.h>
#include <sys/priv.h>
#include <sys/proc.h>
#include <sys/sbuf.h>
#include <sys/sx.h>
#include <sys/sysctl.h>
#include <sys/mach/mach_types.h>
#include <sys/mach/message.h>
#include <sys/mach/kern_return.h>
#include <sys/mach/port.h>
#include <sys/mach/vm_types.h>
#include <sys/mach_debug/ipc_info.h>
#include <sys/mach_debug/hash_info.h>
#if 0
#include <sys/mach/host.h>
#include <kern/misc_protos.h>
#include <vm/vm_map.h>
#include <vm/vm_kern.h>
#endif
#include <sys/mach/ipc/ipc_space.h>
#include <sys/mach/ipc/ipc_port.h>
#include <sys/mach/ipc/ipc_hash.h>
#include <sys/mach/ipc/ipc_table.h>
#include <sys/mach/ipc/ipc_right.h>
#include <sys/mach/ipc/ipc_entry.h>
#include <sys/mach/ipc/ipc_kmsg.h>
#include <sys/mach/ipc/ipc_pset.h>
#include <sys/mach/task.h>
#include <sys/mach/thread.h>
#include <sys/mach/mach_port_server.h>

#include <vm/vm.h>
#include <vm/vm_kern.h>
#include <vm/vm_extern.h>

#include <crypto/siphash/siphash.h>

/*
 * nextbsd-kernel#155: the wire layout of the ipc_info types is all
 * 32-bit fields on every arch, and must match mach_debug_types.defs
 * (struct[6]/[6]/[7]/[9] of natural_t) and userland's ipc_info.h.
 */
CTASSERT(sizeof(ipc_info_space_t) == 6 * sizeof(natural_t));
CTASSERT(sizeof(ipc_info_space_basic_t) == 6 * sizeof(natural_t));
CTASSERT(sizeof(ipc_info_name_t) == 7 * sizeof(natural_t));
CTASSERT(sizeof(ipc_info_tree_name_t) == 9 * sizeof(natural_t));
CTASSERT(sizeof(natural_t) == 4);
/* Apple's name layout (m5, port.h): the generation is the low byte */
CTASSERT(MACH_PORT_NGEN(MACH_PORT_NAME_DEAD) == 0xffU);

/*
 * iin_object is a natural_t, so it cannot carry a 64-bit pointer, and a
 * kernel address must not leave the kernel anyway. Report a per-boot
 * keyed SipHash of the object pointer instead: stable within one boot,
 * so a tool can match a send right to its receive right across tasks,
 * without revealing the address (the intent of XNU's VM_KERNEL_ADDRPERM).
 * NULL objects report 0; a hash that folds to 0 reports 1.
 */
static uint8_t ipc_info_objid_key[SIPHASH_KEY_LENGTH];

static void
ipc_info_objid_sysinit(void *arg __unused)
{
	arc4random_buf(ipc_info_objid_key, sizeof(ipc_info_objid_key));
}
SYSINIT(ipc_info_objid, SI_SUB_KLD, SI_ORDER_ANY, ipc_info_objid_sysinit,
    NULL);

static natural_t
ipc_info_objid(const void *obj)
{
	SIPHASH_CTX ctx;
	uintptr_t addr;
	uint64_t h;
	natural_t id;

	if (obj == NULL)
		return (0);
	addr = (uintptr_t)obj;
	h = SipHash24(&ctx, ipc_info_objid_key, &addr, sizeof(addr));
	id = (natural_t)(h ^ (h >> 32));
	return (id != 0 ? id : 1);
}

/*
 *	Routine:	mach_port_get_srights [kernel call]
 *	Purpose:
 *		Retrieve the number of extant send rights
 *		that a receive right has.
 *	Conditions:
 *		Nothing locked.
 *	Returns:
 *		KERN_SUCCESS		Retrieved number of send rights.
 *		KERN_INVALID_TASK	The space is null.
 *		KERN_INVALID_TASK	The space is dead.
 *		KERN_INVALID_NAME	The name doesn't denote a right.
 *		KERN_INVALID_RIGHT	Name doesn't denote receive rights.
 */

kern_return_t
mach_port_get_srights(
	ipc_space_t		space,
	mach_port_name_t		name,
	mach_port_rights_t	*srightsp)
{
	ipc_port_t port = IP_NULL;	/* see ipc_object_translate */
	kern_return_t kr;
	mach_port_rights_t srights;

	if (space == IS_NULL)
		return KERN_INVALID_TASK;

	kr = ipc_port_translate_receive(space, name, &port);
	if (kr != KERN_SUCCESS)
		return kr;
	/* port is locked and active */

	srights = port->ip_srights;
	ip_unlock(port);

	*srightsp = srights;
	return KERN_SUCCESS;
}
#if 0
/*
 *	Routine:	host_ipc_hash_info
 *	Purpose:
 *		Return information about the global reverse hash table.
 *	Conditions:
 *		Nothing locked.  Obeys CountInOut protocol.
 *	Returns:
 *		KERN_SUCCESS		Returned information.
 *		KERN_INVALID_HOST	The host is null.
 *		KERN_RESOURCE_SHORTAGE	Couldn't allocate memory.
 */

kern_return_t
host_ipc_hash_info(
	host_t				host,
	hash_info_bucket_array_t	*infop,
	mach_msg_type_number_t 		*countp)
{
	vm_offset_t addr;
	vm_size_t size;
	hash_info_bucket_t *info;
	unsigned int potential, actual;
	kern_return_t kr;

	if (host == HOST_NULL)
		return KERN_INVALID_HOST;

	/* start with in-line data */

	info = *infop;
	potential = *countp;

	for (;;) {
		actual = ipc_hash_info(info, potential);
		if (actual <= potential)
			break;

		/* allocate more memory */

		if (info != *infop)
			kmem_free(ipc_kernel_map, addr, size);

		size = round_page(actual * sizeof *info);
		kr = kmem_alloc_pageable(ipc_kernel_map, &addr, size);
		if (kr != KERN_SUCCESS)
			return KERN_RESOURCE_SHORTAGE;

		info = (hash_info_bucket_t *) addr;
		potential = size/sizeof *info;
	}

	if (info == *infop) {
		/* data fit in-line; nothing to deallocate */

		*countp = actual;
	} else if (actual == 0) {
		kmem_free(ipc_kernel_map, addr, size);

		*countp = 0;
	} else {
		vm_map_copy_t copy;
		vm_size_t used;

		used = round_page(actual * sizeof *info);

		if (used != size)
			kmem_free(ipc_kernel_map, addr + used, size - used);

		kr = vm_map_copyin(kernel_map, addr, used,
				   TRUE, &copy);
		assert(kr == KERN_SUCCESS);

		*infop = (hash_info_bucket_t *) copy;
		*countp = actual;
	}

	return KERN_SUCCESS;
}
#endif

/*
 *	Routine:	mach_port_space_info
 *	Purpose:
 *		Returns information about an IPC space: one
 *		ipc_info_name_t per name-table slot, and an empty
 *		tree array (the splay tree is gone).
 *	Conditions:
 *		Nothing locked.
 *	Returns:
 *		KERN_SUCCESS		Returned information.
 *		KERN_INVALID_TASK	The space is null.
 *		KERN_INVALID_TASK	The space is dead.
 *		KERN_RESOURCE_SHORTAGE	Couldn't allocate memory.
 *
 *	nextbsd-kernel#155: rewritten for the #151 slot table. The old
 *	body assumed old-MIG in-line CountInOut buffers and ipc_kernel_map
 *	wired memory, and copied the raw ie_object pointer out. This one
 *	allocates with the space unlocked (it is an rwlock), retries if the
 *	table grew, and returns the array the way mach_port_get_set_status
 *	does: vm_map_copyin(kernel_map, ...), which frees the M_MACH_VM
 *	source.
 */

kern_return_t
mach_port_space_info(
	ipc_space_t			space,
	ipc_info_space_t		*infop,
	ipc_info_name_array_t		*tablep,
	mach_msg_type_number_t 		*tableCntp,
	ipc_info_tree_name_array_t	*treep,
	mach_msg_type_number_t 		*treeCntp)
{
	ipc_info_name_t *table_info;
	ipc_entry_num_t bound;		/* table_info holds this many */
	struct ipc_entry_slot *table;
	ipc_entry_num_t tsize;
	mach_port_index_t index;
	vm_map_copy_t copy;
	kern_return_t kr;

	if (space == IS_NULL)
		return KERN_INVALID_TASK;

	table_info = NULL;
	bound = 0;
	for (;;) {
		is_read_lock(space);
		if (!space->is_active) {
			is_read_unlock(space);
			free(table_info, M_MACH_VM);
			return KERN_INVALID_TASK;
		}
		tsize = space->is_table_size;
		if (table_info != NULL && tsize <= bound)
			break;
		is_read_unlock(space);

		free(table_info, M_MACH_VM);
		bound = tsize;
		table_info = malloc(MAX(bound, 1) * sizeof(*table_info),
		    M_MACH_VM, M_WAITOK | M_ZERO);
	}
	/* space is read-locked and active; we have enough memory */

	bzero(infop, sizeof(*infop));
	infop->iis_genno_mask = MACH_PORT_NGEN(MACH_PORT_NAME_DEAD);
	infop->iis_table_size = tsize;
	/*
	 * The name table doubles up to mach.ipc_space_max_entries (#151);
	 * is_table_next now sizes only the reverse hash, so there is no
	 * meaningful "next size" to report.
	 */
	infop->iis_table_next = 0;
	/* iis_tree_size, iis_tree_small, iis_tree_hash: no tree, 0 */

	table = space->is_table;
	for (index = 0; index < tsize; index++) {
		ipc_info_name_t *iin = &table_info[index];
		ipc_entry_t entry = table[index].ies_entry;
		ipc_entry_bits_t bits;

		if (entry == IE_NULL) {
			/* empty: the name this slot would issue next */
			iin->iin_name = MACH_PORT_MAKE(index,
			    table[index].ies_gen);
			continue;
		}

		bits = entry->ie_bits;
		iin->iin_name = entry->ie_name;
		iin->iin_collision = 0;
		iin->iin_type = IE_BITS_TYPE(bits);
		if ((bits & MACH_PORT_TYPE_PORT_RIGHTS) != MACH_PORT_TYPE_NONE &&
		    entry->ie_request != 0)
			iin->iin_type |= MACH_PORT_TYPE_DNREQUEST;
		iin->iin_urefs = IE_BITS_UREFS(bits);
		iin->iin_object = ipc_info_objid(entry->ie_object);
		iin->iin_next = entry->ie_next;
		iin->iin_hash = entry->ie_index;
	}
	is_read_unlock(space);

	if (tsize == 0) {
		free(table_info, M_MACH_VM);
		copy = VM_MAP_COPY_NULL;
	} else {
		/* frees table_info, on failure too */
		kr = vm_map_copyin(kernel_map, (vm_offset_t)table_info,
		    tsize * sizeof(*table_info), FALSE, &copy);
		if (kr != KERN_SUCCESS)
			return KERN_RESOURCE_SHORTAGE;
	}

	*tablep = (ipc_info_name_t *) copy;
	*tableCntp = tsize;
	*treep = (ipc_info_tree_name_t *) VM_MAP_COPY_NULL;
	*treeCntp = 0;
	return KERN_SUCCESS;
}

/*
 *	Routine:	mach_port_dnrequest_info
 *	Purpose:
 *		Returns information about the dead-name requests
 *		registered with the named receive right.
 *	Conditions:
 *		Nothing locked.
 *	Returns:
 *		KERN_SUCCESS		Retrieved information.
 *		KERN_INVALID_TASK	The space is null.
 *		KERN_INVALID_TASK	The space is dead.
 *		KERN_INVALID_NAME	The name doesn't denote a right.
 *		KERN_INVALID_RIGHT	Name doesn't denote receive rights.
 */

kern_return_t
mach_port_dnrequest_info(
	ipc_space_t	space,
	mach_port_name_t	name,
	unsigned int	*totalp,
	unsigned int	*usedp)
{
	unsigned int total, used;
	ipc_port_t port = IP_NULL;	/* see ipc_object_translate */
	kern_return_t kr;

	if (space == IS_NULL)
		return KERN_INVALID_TASK;

	kr = ipc_port_translate_receive(space, name, &port);
	if (kr != KERN_SUCCESS)
		return kr;
	/* port is locked and active */

	if (port->ip_dnrequests == IPR_NULL) {
		total = 0;
		used = 0;
	} else {
		ipc_port_request_t dnrequests = port->ip_dnrequests;
		ipc_port_request_index_t index;

		total = dnrequests->ipr_size->its_size;

		for (index = 1, used = 0;
		     index < total; index++) {
			ipc_port_request_t ipr = &dnrequests[index];

			if (ipr->ipr_name != MACH_PORT_NAME_NULL)
				used++;
		}
	}
	ip_unlock(port);

	*totalp = total;
	*usedp = used;
	return KERN_SUCCESS;
}

#if 0
/*
 *	Routine:	mach_port_kernel_object [kernel call]
 *	Purpose:
 *		Retrieve the type and address of the kernel object
 *		represented by a send or receive right.
 *	Conditions:
 *		Nothing locked.
 *	Returns:
 *		KERN_SUCCESS		Retrieved kernel object info.
 *		KERN_INVALID_TASK	The space is null.
 *		KERN_INVALID_TASK	The space is dead.
 *		KERN_INVALID_NAME	The name doesn't denote a right.
 *		KERN_INVALID_RIGHT	Name doesn't denote
 *					send or receive rights.
 */

kern_return_t
mach_port_kernel_object(
	ipc_space_t	space,
	mach_port_name_t	name,
	unsigned int	*typep,
	/* vm_offset_t */	unsigned int *addrp)
{
	ipc_entry_t entry;
	ipc_port_t port;
	kern_return_t kr;

	kr = ipc_right_lookup_read(space, name, &entry);
	if (kr != KERN_SUCCESS)
		return kr;
	/* space is read-locked and active */

	if ((entry->ie_bits & MACH_PORT_TYPE_SEND_RECEIVE) == 0) {
		is_read_unlock(space);
		return KERN_INVALID_RIGHT;
	}

	port = (ipc_port_t) entry->ie_object;
	assert(port != IP_NULL);

	ip_lock(port);
	is_read_unlock(space);

	if (!ip_active(port)) {
		ip_unlock(port);
		return KERN_INVALID_RIGHT;
	}

	*typep = (unsigned int) ip_kotype(port);
	*addrp = (vm_offset_t) port->ip_kobject;
	ip_unlock(port);
	return KERN_SUCCESS;
}
#endif


/*
 *	Routine:	mach_port_kobject [kernel call]
 *	Purpose:
 *		Retrieve the type and address of the kernel object
 *		represented by a send or receive right. Returns
 *		the kernel address in a mach_vm_address_t to
 *		mask potential differences in kernel address space
 *		size.
 *	Conditions:
 *		Nothing locked.
 *	Returns:
 *		KERN_SUCCESS		Retrieved kernel object info.
 *		KERN_INVALID_TASK	The space is null.
 *		KERN_INVALID_TASK	The space is dead.
 *		KERN_INVALID_NAME	The name doesn't denote a right.
 *		KERN_INVALID_RIGHT	Name doesn't denote
 *					send or receive rights.
 */

#if !MACH_IPC_DEBUG
kern_return_t
mach_port_kobject(
	__unused ipc_space_t		space,
	__unused mach_port_name_t	name,
	__unused natural_t		*typep,
	__unused mach_vm_address_t	*addrp)
{
        return KERN_FAILURE;
}
#endif

/*
 * mach.port_info: what the kernel knows of a process's port names, for
 * finding where a message or a reply went when a receive never returns
 * (lsmp does not run in the Apple jail).  Root writes "PID NAME" and reads
 * the answer back:
 *
 *	sysctl mach.port_info="71292 0x6107"; sysctl -n mach.port_info
 *
 * NAME 0 (or left out) lists every name of the process.  A name gives the
 * port behind it: who receives it, the messages queued on it (each with
 * the port its reply goes to), and every process that holds a right to it.
 * Ports are named by the keyed hash mach_port_space_info reports, never by
 * address.
 */
#define	PORT_INFO_BUF		(256 * 1024)
#define	PORT_INFO_REPLIES	8

static struct sx port_info_sx;
SX_SYSINIT(mach_port_info, &port_info_sx, "mach port info");
static pid_t port_info_pid;
static mach_port_name_t port_info_name;

static void	port_info_receiver_depth(struct sbuf *sb, ipc_port_t port,
		    int depth);

/* Who receives the port.  The port is locked. */
static void
port_info_receiver(struct sbuf *sb, ipc_port_t port)
{

	port_info_receiver_depth(sb, port, 0);
}

/*
 * port_info_receiver; an in-transit port also says which port's queue
 * holds the message carrying its receive right, and who receives that
 * one, up to 4 ports along.  Each is only try-locked (the diagnostic must
 * not wait on, or deadlock with, the IPC it looks at); "busy" when locked.
 */
static void
port_info_receiver_depth(struct sbuf *sb, ipc_port_t port, int depth)
{
	ipc_port_t dest;
	ipc_space_t space;
	struct proc *p;

	if (!ip_active(port)) {
		sbuf_cat(sb, "dead");
	} else if (port->ip_receiver_name == MACH_PORT_NAME_NULL) {
		dest = port->ip_destination;
		if (dest == IP_NULL) {
			sbuf_cat(sb, "in limbo");
			return;
		}
		sbuf_printf(sb, "in transit, in a message on port %08x",
		    ipc_info_objid(dest));
		if (depth >= 3) {
			sbuf_cat(sb, " (...)");
		} else if (ip_lock_try(dest)) {
			sbuf_cat(sb, " (");
			port_info_receiver_depth(sb, dest, depth + 1);
			sbuf_printf(sb, ", queued %u)", dest->ip_msgcount);
			ip_unlock(dest);
		} else {
			sbuf_cat(sb, " (busy)");
		}
	} else if ((space = port->ip_receiver) == ipc_space_kernel) {
		sbuf_printf(sb, "kernel (kobject type %u)", ip_kotype(port));
	} else if (space == ipc_space_reply) {
		sbuf_cat(sb, "reply space");
	} else if (space != IS_NULL && space->is_task != NULL &&
	    (p = space->is_task->itk_p) != NULL) {
		sbuf_printf(sb, "pid %d name 0x%x", p->p_pid,
		    port->ip_receiver_name);
	} else {
		sbuf_printf(sb, "a space without a process, name 0x%x",
		    port->ip_receiver_name);
	}
}

/*
 * A queued message's inline data, the last 64 bytes of its body at most,
 * in hex and as text: what an XPC message says (its payload is at the
 * end; for a complex message the descriptors before it are skipped, as
 * the kernel's hold kernel addresses).  The port is locked.
 */
static void
port_info_body(struct sbuf *sb, const mach_msg_header_t *hdr)
{
	const uint8_t *b, *end;
	size_t len;
	u_int i;

	if (hdr->msgh_size <= sizeof(*hdr))
		return;
	end = (const uint8_t *)hdr + hdr->msgh_size;
	b = (const uint8_t *)(hdr + 1);
	len = end - b;
	if (len > 64) {
		b = end - 64;
		len = 64;
	}
	sbuf_cat(sb, "    body:");
	for (i = 0; i < len; i++)
		sbuf_printf(sb, "%s%02x", i % 4 == 0 ? " " : "", b[i]);
	sbuf_cat(sb, "\n    text: ");
	for (i = 0; i < len; i++)
		sbuf_putc(sb, b[i] >= 0x20 && b[i] < 0x7f ? b[i] : '.');
	sbuf_putc(sb, '\n');
}

/*
 * One port.  With replies, its queued messages too, and a reference to
 * the reply port of the first few for the caller to describe and release.
 * Takes the port lock; the caller may hold a space lock.
 */
static void
port_info_port(struct sbuf *sb, ipc_port_t port, ipc_port_t *replies,
    int *nrepliesp)
{
	struct ipc_pset_member *m;
	ipc_kmsg_queue_t queue;
	ipc_kmsg_t kmsg;
	mach_msg_header_t *hdr;
	ipc_port_t reply;
	int n;

	ip_lock(port);
	sbuf_printf(sb, "port %08x: ", ipc_info_objid(port));
	port_info_receiver(sb, port);
	if (!ip_active(port)) {
		sbuf_printf(sb, ", refs %u\n", port->ip_references);
		ip_unlock(port);
		return;
	}
	sbuf_printf(sb, ", queued %u of %u, seqno %u, send rights %u, "
	    "send-once %u, mscount %u, refs %u", port->ip_msgcount,
	    port->ip_qlimit, port->ip_seqno, port->ip_srights,
	    port->ip_sorights, port->ip_mscount, port->ip_references);
	if (port->ip_thread_pool.thr_acts != NULL)
		sbuf_cat(sb, ", a receiver waits");
	if (port->ip_blocked.ithq_base != NULL)
		sbuf_cat(sb, ", senders blocked");
	if (port->ip_nknotes != 0)
		sbuf_printf(sb, ", %d knotes", port->ip_nknotes);
	TAILQ_FOREACH(m, &port->ip_psets, ipm_port_link)
		sbuf_printf(sb, ", in set %08x%s",
		    ipc_info_objid(m->ipm_pset),
		    m->ipm_pset->ips_thread_pool.thr_acts != NULL ?
		    " (a receiver waits)" : "");
	sbuf_putc(sb, '\n');

	if (replies != NULL) {
		queue = &port->ip_messages.imq_messages;
		n = 0;
		for (kmsg = ipc_kmsg_queue_first(queue); kmsg != IKM_NULL;
		    kmsg = ipc_kmsg_queue_next(queue, kmsg)) {
			hdr = kmsg->ikm_header;
			reply = (ipc_port_t)hdr->msgh_local_port;
			sbuf_printf(sb, "  message %d: id %d (0x%x), size %u, "
			    "bits 0x%x, reply port %08x\n", n, hdr->msgh_id,
			    hdr->msgh_id, hdr->msgh_size, hdr->msgh_bits,
			    IP_VALID(reply) ? ipc_info_objid(reply) : 0);
			port_info_body(sb, hdr);
			if (IP_VALID(reply) &&
			    *nrepliesp < PORT_INFO_REPLIES) {
				ip_reference(reply);
				replies[(*nrepliesp)++] = reply;
			}
			if (++n == 64) {
				sbuf_cat(sb, "  ...\n");
				break;
			}
		}
	}
	ip_unlock(port);
}

/* One name of a space.  The space is read-locked. */
static void
port_info_entry(struct sbuf *sb, ipc_entry_t entry, boolean_t with_port)
{
	ipc_entry_bits_t bits = entry->ie_bits;

	sbuf_printf(sb, "name 0x%x:%s%s%s%s%s urefs %u", entry->ie_name,
	    (bits & MACH_PORT_TYPE_RECEIVE) ? " receive" : "",
	    (bits & MACH_PORT_TYPE_SEND) ? " send" : "",
	    (bits & MACH_PORT_TYPE_SEND_ONCE) ? " send-once" : "",
	    (bits & MACH_PORT_TYPE_PORT_SET) ? " set" : "",
	    (bits & MACH_PORT_TYPE_DEAD_NAME) ? " dead-name" : "",
	    IE_BITS_UREFS(bits));
	if ((bits & MACH_PORT_TYPE_PORT_RIGHTS) != 0 && entry->ie_request != 0)
		sbuf_cat(sb, " dnrequest");
	if (bits & MACH_PORT_TYPE_PORT_SET) {
		sbuf_printf(sb, ", set %08x%s\n",
		    ipc_info_objid(entry->ie_object),
		    entry->ie_object != IO_NULL &&
		    ((ipc_pset_t)entry->ie_object)->ips_thread_pool.thr_acts !=
		    NULL ? " (a receiver waits)" : "");
	} else if (with_port && (bits & MACH_PORT_TYPE_PORT_RIGHTS) != 0 &&
	    entry->ie_object != IO_NULL) {
		sbuf_cat(sb, ", ");
		port_info_port(sb, (ipc_port_t)entry->ie_object, NULL, NULL);
	} else {
		sbuf_putc(sb, '\n');
	}
}

/* Every process that names the port.  allproc is locked. */
static void
port_info_holders(struct sbuf *sb, ipc_port_t port)
{
	struct proc *p;
	ipc_space_t space;
	ipc_entry_t entry;
	task_t task;
	mach_port_index_t index;

	FOREACH_PROC_IN_SYSTEM(p) {
		if (p->p_state != PRS_NORMAL ||
		    (task = mach_proc_task(p)) == TASK_NULL ||
		    (space = task->itk_space) == IS_NULL)
			continue;
		is_read_lock(space);
		if (space->is_active) {
			for (index = 0; index < space->is_table_size;
			    index++) {
				entry = space->is_table[index].ies_entry;
				if (entry == IE_NULL || entry->ie_object !=
				    (ipc_object_t)port)
					continue;
				sbuf_printf(sb, "  pid %d (%s) ", p->p_pid,
				    p->p_comm);
				port_info_entry(sb, entry, FALSE);
			}
		}
		is_read_unlock(space);
	}
}

static void
port_info_report(struct sbuf *sb, pid_t pid, mach_port_name_t name)
{
	ipc_port_t replies[PORT_INFO_REPLIES], port;
	struct proc *p;
	struct thread *td;
	thread_t thread;
	ipc_space_t space;
	ipc_entry_t entry;
	task_t task;
	mach_port_index_t index;
	int i, nreplies;

	sx_slock(&allproc_lock);
	/* allproc keeps the process, and so its task's space, in place */
	p = pfind(pid);
	if (p == NULL) {
		sbuf_printf(sb, "pid %d: no such process\n", pid);
		goto out;
	}
	task = mach_proc_task(p);
	sbuf_printf(sb, "pid %d (%s)\n", pid, p->p_comm);
	if (name == MACH_PORT_NAME_NULL) {
		/*
		 * What each thread last waited for in Mach IPC (read
		 * unlocked: a hint).  "in progress" with an object no port
		 * or set below says a receiver waits on is a thread that
		 * left its wait list and was never woken.
		 */
		FOREACH_THREAD_IN_PROC(p, td) {
			thread = mach_td_thread(td);
			if (thread == THREAD_NULL)
				continue;
			sbuf_printf(sb, "thread %d (%s): state 0x%x%s, "
			    "object %08x, listed %d, timeout %u, kmsg %d\n",
			    td->td_tid, td->td_wmesg != NULL && TD_IS_SLEEPING(td) ?
			    td->td_wmesg : "-", thread->ith_state,
			    thread->ith_state == MACH_RCV_IN_PROGRESS ||
			    thread->ith_state == MACH_RCV_IN_PROGRESS_TIMED ?
			    " (receive in progress)" :
			    thread->ith_state == MACH_SEND_IN_PROGRESS ?
			    " (send in progress)" : "",
			    ipc_info_objid(thread->ith_object),
			    thread->ith_active, thread->timeout,
			    thread->ith_kmsg != IKM_NULL);
		}
	}
	PROC_UNLOCK(p);
	if (task == TASK_NULL || (space = task->itk_space) == IS_NULL) {
		sbuf_cat(sb, "no Mach task\n");
		goto out;
	}

	port = IP_NULL;
	is_read_lock(space);
	if (!space->is_active) {
		sbuf_cat(sb, "its space is dead\n");
	} else if (name == MACH_PORT_NAME_NULL) {
		for (index = 0; index < space->is_table_size; index++) {
			entry = space->is_table[index].ies_entry;
			if (entry != IE_NULL)
				port_info_entry(sb, entry, TRUE);
		}
	} else if ((entry = ipc_entry_lookup(space, name)) == IE_NULL) {
		sbuf_printf(sb, "name 0x%x: not a right\n", name);
	} else {
		port_info_entry(sb, entry, FALSE);
		if ((entry->ie_bits & MACH_PORT_TYPE_PORT_RIGHTS) != 0 &&
		    entry->ie_object != IO_NULL) {
			port = (ipc_port_t)entry->ie_object;
			ip_reference(port);
		}
	}
	is_read_unlock(space);

	if (port != IP_NULL) {
		nreplies = 0;
		port_info_port(sb, port, replies, &nreplies);
		sbuf_cat(sb, "held by:\n");
		port_info_holders(sb, port);
		for (i = 0; i < nreplies; i++) {
			sbuf_cat(sb, "reply ");
			port_info_port(sb, replies[i], NULL, NULL);
			port_info_holders(sb, replies[i]);
		}
		sx_sunlock(&allproc_lock);
		for (i = 0; i < nreplies; i++)
			ip_release(replies[i]);
		ip_release(port);
		return;
	}
out:
	sx_sunlock(&allproc_lock);
}

static int
sysctl_mach_port_info(SYSCTL_HANDLER_ARGS)
{
	char in[64], *end, *buf;
	struct sbuf sb;
	unsigned long pid, name;
	int error;

	error = priv_check(req->td, PRIV_SYSCTL_DEBUG);
	if (error != 0)
		return (error);

	if (req->newptr != NULL) {
		if (req->newlen >= sizeof(in))
			return (EINVAL);
		error = SYSCTL_IN(req, in, req->newlen);
		if (error != 0)
			return (error);
		in[req->newlen] = '\0';
		pid = strtoul(in, &end, 0);
		if (end == in)
			return (EINVAL);
		name = strtoul(end, NULL, 0);
		sx_xlock(&port_info_sx);
		port_info_pid = (pid_t)pid;
		port_info_name = (mach_port_name_t)name;
		sx_xunlock(&port_info_sx);
		return (0);
	}
	if (req->oldptr == NULL)
		return (SYSCTL_OUT(req, NULL, PORT_INFO_BUF));

	/* a fixed buffer: the report is made under mutexes */
	buf = malloc(PORT_INFO_BUF, M_MACH_VM, M_WAITOK);
	sbuf_new(&sb, buf, PORT_INFO_BUF, SBUF_FIXEDLEN);
	sx_slock(&port_info_sx);
	pid = port_info_pid;
	name = port_info_name;
	sx_sunlock(&port_info_sx);
	if (pid == 0)
		sbuf_cat(&sb, "write \"PID NAME\" first (NAME 0: all)\n");
	else
		port_info_report(&sb, (pid_t)pid, (mach_port_name_t)name);
	if (sbuf_finish(&sb) != 0)
		sbuf_cat(&sb, "");	/* truncated: give what fits */
	error = SYSCTL_OUT(req, sbuf_data(&sb), sbuf_len(&sb) + 1);
	sbuf_delete(&sb);
	free(buf, M_MACH_VM);
	return (error);
}

SYSCTL_DECL(_mach);
SYSCTL_PROC(_mach, OID_AUTO, port_info,
    CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_MPSAFE, NULL, 0,
    sysctl_mach_port_info, "A",
    "write \"PID NAME\", read what the kernel knows of that port");
