/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * IOKit's MIG types as the kernel server sees them (xnu's
 * osfmk/device/device_types.h with KERNEL and IOKIT), for the server
 * generated from device.defs (compat/mach/iokit_server.c).  The objects are
 * mach.ko's (compat/mach/iokit.c): io_object_t is a registry entry,
 * iterator or notification, io_connect_t a user client connection.
 */

#ifndef _SYS_MACH_IOKIT_TYPES_H_
#define	_SYS_MACH_IOKIT_TYPES_H_

#include <sys/types.h>
#include <sys/mach/port.h>
#include <sys/mach/vm_types.h>
#include <sys/mach/clock_types.h>

typedef char		io_name_t[128];
typedef char		io_string_t[512];
typedef char		io_string_inband_t[4096];
typedef char		io_struct_inband_t[4096];
typedef char		*io_buf_ptr_t;	/* OOL: a vm_map_copy_t */

typedef uint64_t	io_user_scalar_t;
typedef uint64_t	io_user_reference_t;
typedef int		io_scalar_inband_t[16];
typedef natural_t	io_async_ref_t[8];
typedef io_user_scalar_t io_scalar_inband64_t[16];
typedef io_user_reference_t io_async_ref64_t[8];

struct iokit_object;
typedef struct iokit_object	*io_object_t;
typedef struct iokit_object	*io_connect_t;

/* compat/mach/iokit.c: the generated server's intran/outtran/destructor */
io_object_t	iokit_lookup_object_port(mach_port_t port);
mach_port_t	iokit_make_object_port(io_object_t obj);
void		iokit_remove_reference(io_object_t obj);
io_connect_t	iokit_lookup_connect_port(mach_port_t port);
mach_port_t	iokit_make_connect_port(io_connect_t obj);
void		iokit_remove_connect_reference(io_connect_t obj);

/* task_t arguments, as the other generated servers convert them */
#define	convert_port_to_task_mig(port)	convert_port_to_task(port)
#define	task_deallocate_mig(task)	task_deallocate(task)

#endif /* !_SYS_MACH_IOKIT_TYPES_H_ */
