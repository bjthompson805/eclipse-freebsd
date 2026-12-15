/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * apple_sep(4) ioctls on /dev/apple_sep0 (root only). See apple_sep.c.
 */

#ifndef	_ARM64_APPLE_APPLE_SEP_H_
#define	_ARM64_APPLE_APPLE_SEP_H_

#include <sys/ioccom.h>
#include <sys/types.h>

/* The xART gigalocker's file extent: slots of 0x9000 bytes. */
#define	APPLE_SEP_XART_SIZE	0x600000

/*
 * A read-only snapshot of the gigalocker (the .gl file of the
 * iBootSystemContainer's xART volume), read by sepctl(8). Only before
 * APPLE_SEP_START; the driver checks every record and requires both root
 * records. offset is where the extent starts on the disk (for the log).
 */
struct apple_sep_xart {
	const void	*buf;
	size_t		len;		/* APPLE_SEP_XART_SIZE */
	uint64_t	offset;
};
#define	APPLE_SEP_XART		_IOW('S', 1, struct apple_sep_xart)

/*
 * Registers with the running enclave (once per boot) and brings it up to
 * "ready" in the background: dev.apple_sep.0.phase tells how far it got.
 */
#define	APPLE_SEP_START		_IO('S', 2)

/* Up to 16 words from the enclave's RNG; only when ready. */
struct apple_sep_entropy {
	uint32_t	n;		/* in: words wanted; out: words got */
	uint32_t	words[16];
};
#define	APPLE_SEP_ENTROPY	_IOWR('S', 3, struct apple_sep_entropy)

#endif /* _ARM64_APPLE_APPLE_SEP_H_ */
