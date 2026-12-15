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

/*
 * One request to the boot-policy service (endpoint pnon), as macOS's
 * BootPolicy kext passes libbootpolicy's: req is a "hcPB" frame (magic,
 * operation, 24 reserved bytes, then the operation's arguments), the
 * reply a "hrPB" frame (magic, result, 24 bytes, then the data). Only
 * read operations are sent (EPERM otherwise); only when ready. status is
 * the enclave's transport status (0: reply_len bytes came back).
 */
#define	APPLE_SEP_PNON_MAX_IN	(7 * 0x4000)
#define	APPLE_SEP_PNON_MAX_OUT	(5 * 0x4000)
struct apple_sep_pnon {
	const void	*req;
	size_t		req_len;
	void		*reply;
	size_t		reply_len;	/* in: room; out: bytes */
	uint32_t	status;
};
#define	APPLE_SEP_PNON		_IOWR('S', 4, struct apple_sep_pnon)

/*
 * One key-store reference-key operation (endpoint sks, PERFORM_OPERATION),
 * as macOS's AppleKeyStoreUserClient selector 43 sends libaks's: a DER
 * SET OF {UTF8 key, value} whose "o" names the operation, for keybag bag.
 * Only reads are sent: "oskgp" (a system key's public half); EPERM
 * otherwise. status is the enclave's transport status (negative) or, when
 * that is 0, the operation's; result is its DER reply.
 */
#define	APPLE_SEP_SKS_MAX_DER	0x4000
#define	APPLE_SEP_SKS_MAX_OUT	0x4000
struct apple_sep_sks_op {
	int32_t		bag;
	const void	*der;
	size_t		der_len;
	void		*result;
	size_t		result_len;	/* in: room; out: bytes */
	int32_t		status;
};
#define	APPLE_SEP_SKS_OP	_IOWR('S', 5, struct apple_sep_sks_op)

#ifdef _KERNEL
/*
 * The same from the kernel, with kernel buffers (darwin.ko's BootPolicy
 * and AppleKeyStore services, which find them with
 * linker_file_lookup_symbol: no module dependency). ENXIO until the
 * enclave is ready.
 */
typedef int apple_sep_pnon_call_t(const void *req, size_t req_len,
    void *reply, size_t *reply_len, uint32_t *status);
apple_sep_pnon_call_t apple_sep_pnon_call;
typedef int apple_sep_sks_op_t(int32_t bag, const void *der, size_t der_len,
    void *result, size_t *result_len, int32_t *status);
apple_sep_sks_op_t apple_sep_sks_op;
#endif

#endif /* _ARM64_APPLE_APPLE_SEP_H_ */
