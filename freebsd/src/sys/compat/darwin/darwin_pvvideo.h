/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * /dev/darwin_pvvideo: the paravirtual video decoder's host, a FreeBSD
 * program (darwin/pvvideo), on darwin_pvvideo.c's side of VideoToolbox.
 * One program at a time has it open; while none has, the service refuses
 * to open and VideoToolbox decodes on the CPU.
 *
 * read(2) gives one message a call, a struct pvv_msg and its length bytes
 * of data (EMSGSIZE, and the message stays, if they don't fit); it waits
 * for one, or gives EAGAIN with O_NONBLOCK.  poll(2) works.  write(2)
 * takes one, PVV_MESSAGE to a connection's guest: ENXIO if the connection
 * is gone, EAGAIN if the guest's queue is full.
 *
 * mmap(2) maps a surface's memory, at PVV_SURFACE_OFFSET(id) plus an
 * offset in it.
 */

#ifndef _COMPAT_DARWIN_DARWIN_PVVIDEO_H_
#define	_COMPAT_DARWIN_DARWIN_PVVIDEO_H_

#include <sys/types.h>
#include <sys/ioccom.h>

#define	PVV_DEVICE		"darwin_pvvideo"

#define	PVV_UUID_SIZE		16
#define	PVV_SURFACES_MAX	5	/* with a message */
#define	PVV_SEND_MAX		(32 * 1024 * 1024)	/* a guest's message */
#define	PVV_RECEIVE_MAX		16384			/* one to a guest */

/* pvv_msg's kinds */
#define	PVV_MESSAGE		1	/* VideoToolbox's, either way */
#define	PVV_REGISTERED		2	/* data: a session's UUID */
#define	PVV_DEREGISTERED	3	/* data: a session's UUID */
#define	PVV_CLOSED		4	/* the connection is gone */

struct pvv_msg {
	uint32_t	kind;
	uint32_t	conn;		/* a process's connection */
	uint32_t	pid;		/* its process (0 in write) */
	uint32_t	length;		/* of the data that follows */
	uint32_t	surfaces[PVV_SURFACES_MAX];	/* IOSurface IDs, or 0 */
	uint32_t	nsurfaces;
};

/* A surface's plane; EINVAL if there is no such surface or plane. */
struct pvv_surface {
	uint32_t	id;		/* in */
	uint32_t	plane;		/* in */
	uint64_t	size;		/* the whole surface's memory */
	uint64_t	offset;		/* the plane's, in it */
	uint64_t	width, height;
	uint64_t	stride;
	uint32_t	format;		/* the surface's pixel format */
	uint32_t	pad;
};

#define	PVV_IOC_SURFACE		_IOWR('V', 1, struct pvv_surface)

#define	PVV_SURFACE_SHIFT	32
#define	PVV_SURFACE_OFFSET(id)	((off_t)(id) << PVV_SURFACE_SHIFT)

#endif
