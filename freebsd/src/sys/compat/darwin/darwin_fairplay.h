/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * /dev/darwin_fairplay: the program that runs Apple's FairPlayIOKit driver,
 * on darwin_fairplay.c's side of the identity service's calls to it.  One
 * program at a time has it open; while none has, the service refuses to
 * open.
 *
 * read(2) gives one request a call, a struct fph_request and its in_size
 * bytes of input; it waits for one, or gives EAGAIN with O_NONBLOCK.
 * Each FPH_OPEN and FPH_CALL is answered with one write(2): a struct
 * fph_reply and its out_size bytes of output (ENOENT: the caller is gone).
 * Until then FPH_IOC_MEMORY copies from and to the caller's memory.
 */

#ifndef _COMPAT_DARWIN_DARWIN_FAIRPLAY_H_
#define	_COMPAT_DARWIN_DARWIN_FAIRPLAY_H_

#include <sys/types.h>
#include <sys/ioccom.h>

#define	FPH_DEVICE		"darwin_fairplay"

#define	FPH_STRUCT_MAX		4096	/* IOConnectCallStructMethod inline */
#define	FPH_MEMORY_MAX		(1024 * 1024)	/* one FPH_IOC_MEMORY */

/* fph_request's kinds */
#define	FPH_OPEN		1	/* IOServiceOpen; selector: its type */
#define	FPH_CALL		2
#define	FPH_CLOSED		3	/* no reply */

struct fph_request {
	uint32_t	kind;
	uint32_t	conn;
	uint64_t	seq;		/* for the reply */
	uint32_t	pid;
	uint32_t	entitled;	/* FPH_OPEN: has the entitlement */
	uint32_t	selector;
	uint32_t	in_size;	/* of the data that follows */
	uint32_t	out_size;	/* the room for output */
	uint32_t	pad;
};

struct fph_reply {
	uint64_t	seq;
	uint32_t	result;		/* an IOReturn */
	uint32_t	out_size;	/* of the data that follows */
};

struct fph_memory {
	uint64_t	seq;		/* a request not answered yet */
	uint64_t	addr;		/* in its caller */
	uint64_t	buf;		/* in this program */
	uint32_t	size;
	uint32_t	write;		/* to the caller */
};

#define	FPH_IOC_MEMORY		_IOW('F', 1, struct fph_memory)

#endif
