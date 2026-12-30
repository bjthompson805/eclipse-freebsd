/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * What the parts of apple_avd(4) use of each other: apple_avd.c, the
 * hardware; avd_v4l2.c, the programs' interface; and the DRM modules'
 * avddmabuf.ko, which makes dma-bufs of pictures (apple_avd can't: that
 * needs LinuxKPI and drm-kmod's dmabuf.ko).
 */

#ifndef _ARM64_APPLE_AVD_AVD_CORE_H_
#define	_ARM64_APPLE_AVD_AVD_CORE_H_

#include <sys/types.h>

struct vm_object;

/*
 * Memory the decoder can reach: an OBJT_PHYS object of 16K blocks, mapped
 * in the kernel and on each of the decoder's streams (all write-combining).
 * It goes when its last holder does; a program's mapping holds the object.
 */
struct avd_mem {
	void		*sc;		/* apple_avd.c's */
	u_int		refs;
	struct vm_object *obj;
	void		*va;
	uint64_t	iova;		/* the decoder's address for it */
	size_t		size;
};

void	avd_mem_hold(struct avd_mem *m);
void	avd_mem_rele(struct avd_mem *m);

/*
 * The dma-buf side, there while avddmabuf.ko is loaded.  Errors are
 * FreeBSD's.  export: a new descriptor for m (which it holds).  import: the
 * memory of a descriptor made by export, held for the caller.
 */
struct avd_dmabuf_ops {
	int	(*export)(struct avd_mem *m, int flags, int *fd);
	int	(*import)(int fd, struct avd_mem **mp);
};
int	apple_avd_set_dmabuf(const struct avd_dmabuf_ops *ops);

#ifdef _ARM64_APPLE_AVD_AVD_H_		/* within apple_avd.ko */

struct avd_v4l2;

struct avd_mem *avd_mem_alloc(void *sc, size_t size);

/*
 * A stream's formats: the coded size, the decoded one (at least that) and
 * the depth, for ctx->codec; the rest of ctx follows.  Sizes: width a
 * multiple of 64, height of 16.
 */
void	avd_ctx_format(struct avd_ctx *ctx, uint32_t cw, uint32_t ch,
	    uint32_t dw, uint32_t dh, uint32_t depth);
/* The bytes of the plain picture, at the start of a picture's memory. */
size_t	avd_ctx_plain(const struct avd_ctx *ctx);

/*
 * A picture decoded, waited for: from ctx->coded into dst.  0, EINVAL (the
 * parameters), EIO (the decoder failed; it goes on with the next one) or
 * ENXIO (it is given up).  Takes the decoder's lock.
 */
int	avd_decode(void *sc, struct avd_ctx *ctx, struct avd_picture *p,
	    struct avd_decoded_buffer *dst, uint32_t *usec);
void	avd_picture_free(struct avd_picture *p);
/* The codec's own memory of a stream, which decoding makes, freed. */
void	avd_codec_close(struct avd_ctx *ctx);

/* avd_v4l2.c.  Detach: EBUSY while a program has it open. */
int	avd_v4l2_attach(device_t dev, void *sc, struct avd_dev *avd,
	    struct avd_v4l2 **vp);
int	avd_v4l2_detach(struct avd_v4l2 *v);
extern const struct avd_dmabuf_ops *avd_dmabuf;	/* or NULL */

#endif

#endif /* _ARM64_APPLE_AVD_AVD_CORE_H_ */
