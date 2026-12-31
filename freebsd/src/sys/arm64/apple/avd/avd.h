/* SPDX-License-Identifier: GPL-2.0 */
/*
 * What aurora's codec files (avd-hevc.c, avd-inst.h: Linux's
 * drivers/media/platform/apple/avd) need of its avd.h, of videobuf2 and of
 * the kernel, on FreeBSD, so that they stay as they are upstream but for the
 * parts marked __linux__.  The T8142 is the only decoder here.  apple_avd.c
 * is the driver; what it uses of a codec is at the end.
 *
 * Copyright The Asahi Linux Contributors (the structures and constants)
 */

#ifndef _ARM64_APPLE_AVD_AVD_H_
#define	_ARM64_APPLE_AVD_AVD_H_

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/errno.h>
#include <sys/kernel.h>
#include <sys/limits.h>
#include <sys/malloc.h>

#include <arm64/apple/v4l2/v4l2-controls.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t s8;
typedef int32_t s32;
typedef int64_t s64;
typedef uint64_t dma_addr_t;

#define	BIT(n)			(1u << (n))
#define	GENMASK(h, l)		((~0u >> (31 - (h))) & (~0u << (l)))
#define	FIELD_PREP(mask, v)						\
	(((u32)(v) << (ffs(mask) - 1)) & (mask))
#define	ARRAY_SIZE(a)		nitems(a)
#define	DIV_ROUND_UP(n, d)	howmany(n, d)
#undef ALIGN				/* <machine/param.h>'s takes one */
#define	ALIGN(x, a)		roundup2(x, a)
#define	round_down(x, a)	rounddown2(x, a)
#define	min_t(type, a, b)	MIN((type)(a), (type)(b))
#define	max_t(type, a, b)	MAX((type)(a), (type)(b))
#define	WARN_ON(cond)		(cond)
#define	S8_MIN			INT8_MIN
#define	S8_MAX			INT8_MAX
#define	U32_MAX			UINT32_MAX

#define	IS_ENABLED(option)	0
#define	VISIBLE_IF_KUNIT	static
#define	EXPORT_SYMBOL_IF_KUNIT(f) struct __hack
#define	static_assert(cond)	CTASSERT(cond)
#define	noinline_for_stack	__noinline
#define	round_up(x, a)		roundup2(x, a)
/* (one picture at a time, under the decoder's lock) */
#define	WRITE_ONCE(x, v)	((x) = (v))

/* The firmware is the open one. */
#define	avd_backend_is_open(avd)	true
#define	avd_backend_is_qfw(avd)		false
#define	avd_qfw_has_vp_done(avd)	false

MALLOC_DECLARE(M_APPLEAVD);
#define	GFP_KERNEL		(M_WAITOK | M_ZERO)
#define	kzalloc(size, flags)	malloc(size, M_APPLEAVD, flags)
#define	kcalloc(n, size, flags)	mallocarray(n, size, M_APPLEAVD, flags)
#define	kfree(p)		free(p, M_APPLEAVD)
/* (the callers fill it again) */
#define	krealloc_array(p, n, size, flags)				\
	realloc(p, (size_t)(n) * (size), M_APPLEAVD, M_WAITOK)

#define	dev_err(dev, fmt, ...)						\
	device_printf(dev, fmt "%s", ##__VA_ARGS__, "\n")
#define	dev_err_ratelimited(dev, fmt, ...)				\
	device_printf(dev, fmt, ##__VA_ARGS__)

#define	AVD_QUIRK_LSR			BIT(0)
#define	AVD_QUIRK_NO_PIPE_STATE		BIT(1)
#define	AVD_QUIRK_HEVC_V5_HEADER	BIT(2)
#define	AVD_QUIRK_H264_MV_128		BIT(4)

#define	AVD_ALIGN	256	/* most addresses; the compressed ones 128 */
#define	AVD_MAX_INST	512	/* a segment's */
#define	AVD_MAX_FRAMES	16

enum avd_codec {
	AVD_CODEC_HEVC = 0,
	AVD_CODEC_H264 = 1,
	AVD_CODEC_VP9 = 2,
	AVD_CODEC_AV1 = 3
};

enum avd_image_fmt {
	AVD_IMG_FMT_ANY = 0,
	AVD_IMG_FMT_420_8BIT,
	AVD_IMG_FMT_420_10BIT,
	AVD_IMG_FMT_422_8BIT,
	AVD_IMG_FMT_422_10BIT,
};

struct avd_mem;
struct avd_buf {
	void		*cpu;
	dma_addr_t	addr;
	size_t		size;
	struct avd_mem	*mem;		/* apple_avd.c's */
};

struct avd_comp {
	u32		size;
	size_t		start_offset;	/* of the compressed data */
	u32		offsets[4];	/* from there */
};

struct avd_hevc_tile_scratch {
	size_t lf_left;
	size_t lf_left_info;
	size_t az_above;
	size_t sw_left;
};

/* A picture's memory, in videobuf2's shape. */
struct vb2_buffer {
	dma_addr_t	addr;
	size_t		size;
	u64		timestamp;	/* (not set) */
};
struct vb2_v4l2_buffer {
	struct vb2_buffer vb2_buf;
};
enum vb2_buffer_state { VB2_BUF_STATE_DONE, VB2_BUF_STATE_ERROR };
#define	vb2_dma_contig_plane_dma_addr(b, plane)	((b)->addr)
#define	vb2_plane_size(b, plane)		((b)->size)

struct avd_decoded_buffer {
	struct {
		struct vb2_v4l2_buffer vb;
	} base;				/* must be the first */
	struct avd_comp	comp;
	u8		bank;
	bool		valid;		/* has a decoded picture */
	struct {
		bool	is_intra;
	} hevc;
	bool		h264_intra;
	struct {
		unsigned short	width;
		unsigned short	height;
		unsigned int	bit_depth : 4;
	} vp9;
	struct {
		unsigned short	width;		/* less one, as height */
		unsigned short	height;
		unsigned short	upscaled_width;
		unsigned int	bit_depth : 4;
		enum v4l2_av1_frame_type frame_type;
		u32		order_hints[V4L2_AV1_TOTAL_REFS_PER_FRAME];
		u8		ref_frame_idx[V4L2_AV1_REFS_PER_FRAME];
		bool		intrabc;
		size_t		color_size;
		size_t		seg_size;
	} av1;
	/* (freed by avd_av1_close()) */
	struct avd_av1_cdfs *av1_cdfs;
	struct avd_buf	av1_seg;
	struct avd_buf	mem;
};
#define	vb2_to_avd_decoded_buf(b)					\
	__containerof(b, struct avd_decoded_buffer, base.vb.vb2_buf)

struct avd_run {
	struct {
		struct vb2_v4l2_buffer *dst;
	} bufs;
	dma_addr_t coded_in;
	dma_addr_t y_out;
	dma_addr_t uv_out;
	dma_addr_t comp_out;
};

struct avd_variant {
	unsigned int	quirks;
	unsigned int	fifo_slots;
	unsigned char	revision;
};

struct avd_dev {
	device_t	dev;
	const struct avd_variant *variant;
	void		*sc;		/* apple_avd.c's */
};

struct avd_segment {
	size_t	num;
	u32	instructions[AVD_MAX_INST];
};
struct avd_job {
	enum avd_codec	codec;
	size_t		num;		/* the segment being written */
	size_t		max;
	size_t		cap;
	bool		overflow;	/* not to be submitted */
	struct avd_segment *segments;
};

/* Only what the codec files read of a V4L2 format. */
struct avd_fmt {
	struct {
		struct {
			u32 width, height;
			struct { u32 bytesperline; } plane_fmt[1];
		} pix_mp;
	} fmt;
};

/*
 * A stream: a size, its pictures (as many as a program may have buffers for)
 * and the codec's own state.
 */
#define	AVD_PICTURES	64
struct avd_ctx {
	struct avd_dev	*dev;
	enum avd_codec	codec;		/* priv's, too */
	struct avd_fmt	coded_fmt;	/* the size, aligned */
	struct avd_fmt	decoded_fmt;
	enum avd_image_fmt image_fmt;
	bool		decomp;		/* a plain picture is written too */
	struct avd_comp	comp;
	size_t		picture_size;	/* a picture's memory */
	unsigned int	max_frames;
	u32		fifo_size;
	void		*priv;
	struct avd_job	job;
	struct avd_buf	coded;
	struct avd_decoded_buffer pictures[AVD_PICTURES];
};

static inline u32
fmt_height(struct avd_ctx *ctx)
{

	return (ctx->coded_fmt.fmt.pix_mp.height);
}

static inline u32
fmt_width(struct avd_ctx *ctx)
{

	return (ctx->coded_fmt.fmt.pix_mp.width);
}

static inline enum avd_image_fmt
avd_sps_image_fmt(u8 bit_depth_luma_minus8, u8 chroma_format_idc)
{

	if (bit_depth_luma_minus8 == 0)
		return (chroma_format_idc == 2 ? AVD_IMG_FMT_422_8BIT :
		    AVD_IMG_FMT_420_8BIT);
	if (bit_depth_luma_minus8 == 2)
		return (chroma_format_idc == 2 ? AVD_IMG_FMT_422_10BIT :
		    AVD_IMG_FMT_420_10BIT);
	return (AVD_IMG_FMT_ANY);
}

/*
 * The picture a reference names. In place of V4L2's time stamps: its number
 * among the stream's.  One without a picture gives the one being decoded, as
 * upstream does.
 */
static inline struct avd_decoded_buffer *
avd_get_ref_buf(struct avd_ctx *ctx, struct vb2_v4l2_buffer *dst, u64 number)
{

	if (number < AVD_PICTURES && ctx->pictures[number].valid)
		return (&ctx->pictures[number]);
	return (vb2_to_avd_decoded_buf(&dst->vb2_buf));
}

/* The same, but NULL without one.  (A picture's memory stays the same.) */
static inline struct vb2_buffer *
avd_find_ref_gen(struct avd_ctx *ctx, u64 number, u32 *gen)
{

	*gen = 0;
	if (number < AVD_PICTURES && ctx->pictures[number].valid)
		return (&ctx->pictures[number].base.vb.vb2_buf);
	return (NULL);
}

static inline struct vb2_buffer *
avd_find_ref(struct avd_ctx *ctx, u64 number)
{
	u32 gen;

	return (avd_find_ref_gen(ctx, number, &gen));
}

/* One picture at a time so far, so one bank of a codec's scratch memory. */
static inline unsigned int
avd_qfw_picture_banks(const struct avd_dev *avd __unused,
    unsigned int codec __unused)
{

	return (1);
}

/* apple_avd.c; the errors are Linux's (negative) */
int	avd_buf_alloc(struct avd_dev *avd, struct avd_buf *buf, size_t size);
void	avd_buf_free(struct avd_dev *avd, struct avd_buf *buf);
int	avd_init_job(struct avd_ctx *ctx, enum avd_codec codec,
	    size_t segments);

/* What a picture is decoded from; checked by the codec. */
struct avd_hevc_picture {
	struct v4l2_ctrl_hevc_sps	sps;
	struct v4l2_ctrl_hevc_pps	pps;
	struct v4l2_ctrl_hevc_decode_params decode;
	struct v4l2_ctrl_hevc_scaling_matrix scaling;
	struct v4l2_ctrl_hevc_slice_params *slices;
	u32	*entry_points;
	u32	num_slices, num_entry_points;
	u32	payload;		/* the coded data, in ctx->coded */
};
/* (a frame's slices, each after a start code; their headers are read here) */
struct avd_h264_picture {
	struct v4l2_ctrl_h264_sps	sps;
	struct v4l2_ctrl_h264_pps	pps;
	struct v4l2_ctrl_h264_decode_params decode;
	struct v4l2_ctrl_h264_scaling_matrix scaling;
	u32	payload;
};
/* (a frame with its headers, whose sizes frame has) */
struct avd_vp9_picture {
	struct v4l2_ctrl_vp9_frame	frame;
	struct v4l2_ctrl_vp9_compressed_hdr hdr;
	u32	payload;
};
struct avd_av1_picture {
	struct v4l2_ctrl_av1_sequence	seq;
	struct v4l2_ctrl_av1_frame	frame;
	struct v4l2_ctrl_av1_tile_group_entry *tiles;
	u32	num_tiles;
	u32	payload;
};
/* The one of ctx->codec counts. */
struct avd_picture {
	struct avd_av1_picture	av1;
	struct avd_hevc_picture	hevc;
	struct avd_h264_picture	h264;
	struct avd_vp9_picture	vp9;
};

/*
 * avd-hevc.c.  avd_hevc_build() makes ctx->job the program that decodes p
 * into dst; *fifo is the memory for the parsed picture and *kicks how many
 * times the pixel stage is started.  avd_hevc_finish() when the decoder is
 * done with it (or was never given it).
 */
int	avd_hevc_check(struct avd_ctx *ctx, const struct avd_hevc_picture *p);
/* A sequence for this coded size, before there are pictures. */
int	avd_hevc_check_sps(struct avd_ctx *ctx,
	    const struct v4l2_ctrl_hevc_sps *sps);
int	avd_hevc_open(struct avd_ctx *ctx);
void	avd_hevc_close(struct avd_ctx *ctx);
size_t	avd_hevc_picture_tail(u32 width, u32 height);
int	avd_hevc_build(struct avd_ctx *ctx, struct avd_hevc_picture *p,
	    struct avd_decoded_buffer *dst, dma_addr_t *fifo, u32 *kicks);
void	avd_hevc_finish(struct avd_ctx *ctx, struct avd_decoded_buffer *dst);

/* avd-h264.c, likewise; it needs no finish. */
int	avd_h264_check_sps(struct avd_ctx *ctx,
	    const struct v4l2_ctrl_h264_sps *sps);
int	avd_h264_open(struct avd_ctx *ctx);
void	avd_h264_close(struct avd_ctx *ctx);
size_t	avd_h264_picture_tail(struct avd_ctx *ctx, u32 width, u32 height);
int	avd_h264_build(struct avd_ctx *ctx, struct avd_h264_picture *p,
	    struct avd_decoded_buffer *dst, dma_addr_t *fifo, u32 *kicks);

/*
 * avd-vp9.c, likewise.  avd_vp9_finish() after each picture built, whether
 * it was decoded or not: the next one's probabilities follow from it.
 */
int	avd_vp9_check_frame(struct avd_ctx *ctx,
	    const struct v4l2_ctrl_vp9_frame *frame);
int	avd_vp9_open(struct avd_ctx *ctx);
void	avd_vp9_close(struct avd_ctx *ctx);
int	avd_vp9_build(struct avd_ctx *ctx, const struct avd_vp9_picture *p,
	    struct avd_decoded_buffer *dst, dma_addr_t *fifo, u32 *kicks);
void	avd_vp9_finish(struct avd_ctx *ctx, struct avd_decoded_buffer *dst,
	    bool done);

/* avd-av1.c, likewise. */
int	avd_av1_check_sequence(struct avd_ctx *ctx,
	    const struct v4l2_ctrl_av1_sequence *seq);
int	avd_av1_open(struct avd_ctx *ctx);
void	avd_av1_close(struct avd_ctx *ctx);
size_t	avd_av1_picture_tail(u32 width, u32 height);
int	avd_av1_build(struct avd_ctx *ctx, struct avd_av1_picture *p,
	    struct avd_decoded_buffer *dst, dma_addr_t *fifo, u32 *kicks);
void	avd_av1_finish(struct avd_ctx *ctx, struct avd_decoded_buffer *dst,
	    bool done);

#endif /* _ARM64_APPLE_AVD_AVD_H_ */
