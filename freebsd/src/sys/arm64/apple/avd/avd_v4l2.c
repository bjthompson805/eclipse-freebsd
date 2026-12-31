/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * apple_avd(4) for programs: V4L2's memory-to-memory stateless decoder
 * interface with the media request API, as Linux has it (its documentation:
 * dev-stateless-decoder), so that what drives such decoders there does here:
 * libva-v4l2-request for VA-API programs, first of all.
 *
 *	/dev/videoN	the decoder.  A stream is an open of it.
 *	/dev/mediaN	makes requests.
 *
 * A stream has two queues of buffers: OUTPUT, with coded pictures, and
 * CAPTURE, for decoded ones.  A picture's parameters (controls) and its
 * OUTPUT buffer go into a request, a file descriptor of its own; queued, it
 * is decoded into the next CAPTURE buffer.  A buffer decoded into is a
 * reference for later pictures by its time stamp, which is its OUTPUT
 * buffer's.
 *
 * One thread decodes, one picture at a time, for all the streams, in the
 * order their requests were queued in.  Everything here is under v->lock,
 * which that thread doesn't hold while the decoder works: a buffer that is
 * BUF_ACTIVE and a stream that is running are left alone meanwhile.
 *
 * HEVC, H.264, VP9 and AV1, a whole picture a request; one plane a buffer;
 * memory of our own (MMAP, and DMABUF of a buffer exported here).
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/capsicum.h>
#include <sys/conf.h>
#include <sys/fcntl.h>
#include <sys/file.h>
#include <sys/filedesc.h>
#include <sys/filio.h>
#include <sys/kernel.h>
#include <sys/kthread.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/mman.h>
#include <sys/poll.h>
#include <sys/proc.h>
#include <sys/queue.h>
#include <sys/selinfo.h>
#include <sys/stat.h>
#include <sys/sx.h>
#include <sys/user.h>

#include <vm/vm.h>
#include <vm/vm_param.h>
#include <vm/pmap.h>
#include <vm/vm_extern.h>
#include <vm/vm_map.h>
#include <vm/vm_object.h>

#include <arm64/apple/avd/avd.h>
#include <arm64/apple/avd/avd_core.h>
#include <arm64/apple/v4l2/videodev2.h>
#include <arm64/apple/v4l2/media.h>

#define	OUT_BUFS	32
#define	CAP_BUFS	AVD_PICTURES
#define	MAX_SLICES	600		/* H.265's most, level 6.2 */
#define	MAX_ENTRIES	(16 * 1024)
#define	MIN_SIZE	64
#define	MAX_SIZE	8192
#define	MAX_SIZE_H264	4096
#define	MAX_SIZE_VP9	4096
#define	MAX_CODED	(64u << 20)
/* mmap offsets, 32 bits: a page for each buffer, which only names it */
#define	CAP_OFFSET	(1u << 30)

enum buf_state {
	BUF_IDLE,		/* the program's */
	BUF_REQUEST,		/* bound to a request that isn't queued */
	BUF_QUEUED,
	BUF_ACTIVE,		/* the decoder's */
	BUF_DONE
};

struct stream;
struct request;

struct buf {
	struct stream	*s;
	TAILQ_ENTRY(buf) link;		/* the queue's queued or done ones */
	enum buf_state	state;
	bool		exists, output, error;
	uint32_t	index, memory;
	struct avd_mem	*mem;		/* (DMABUF: from queueing it on) */
	uint32_t	size, used;
	struct timeval	stamp;
	uint32_t	sequence;
	struct request	*req;
};
TAILQ_HEAD(bufs, buf);

struct queue {
	struct buf	*buf;		/* [OUT_BUFS or CAP_BUFS] */
	u_int		nbufs;
	struct bufs	queued, done;
	bool		streaming;
	uint32_t	sequence;
};

struct stream {
	struct avd_v4l2	*v;
	struct avd_ctx	ctx;
	uint32_t	coded_size;	/* an OUTPUT buffer's */
	uint32_t	coded_w, coded_h;	/* as asked for */
	uint32_t	dec_w, dec_h, depth;
	bool		depth_known;	/* from an SPS */
	struct v4l2_format colors;	/* OUTPUT's, copied to CAPTURE's */
	struct queue	out, cap;
	struct avd_picture *cur;	/* the controls' values now */
	bool		running;	/* a picture of it is being decoded */
	struct selinfo	sel;
};

enum req_state { REQ_IDLE, REQ_QUEUED, REQ_DONE };

/* p's parts a request has */
#define	HAS_SPS		0x01
#define	HAS_PPS		0x02
#define	HAS_DECODE	0x04
#define	HAS_SCALING	0x08
#define	HAS_SLICES	0x10
#define	HAS_ENTRIES	0x20
#define	HAS_H264_SPS	0x40
#define	HAS_H264_PPS	0x80
#define	HAS_H264_DECODE	0x100
#define	HAS_H264_SCALING 0x200
#define	HAS_VP9_FRAME	0x400
#define	HAS_VP9_HDR	0x800
#define	HAS_AV1_SEQ	0x1000
#define	HAS_AV1_FRAME	0x2000
#define	HAS_AV1_TILES	0x4000
/* the ones that say a stream's depth */
#define	HAS_SEQUENCE	(HAS_SPS | HAS_H264_SPS | HAS_VP9_FRAME | HAS_AV1_SEQ)

struct request {
	struct avd_v4l2	*v;
	u_int		refs;		/* its descriptor's and the queue's */
	enum req_state	state;
	TAILQ_ENTRY(request) link;	/* v->requests */
	struct stream	*s;		/* once it has something of one */
	struct buf	*buf;		/* the OUTPUT buffer */
	struct avd_picture *p;
	u_int		has;
	struct selinfo	sel;
};

struct avd_v4l2 {
	device_t	dev;
	void		*sc;
	struct avd_dev	*avd;
	struct sx	lock;
	struct cdev	*video, *media;
	u_int		opens, nrequests;
	TAILQ_HEAD(, request) requests;	/* queued, in order */
	struct thread	*td;
	bool		stop;
};

const struct avd_dmabuf_ops *avd_dmabuf;
static struct sx avd_dmabuf_lock;
SX_SYSINIT(avd_dmabuf, &avd_dmabuf_lock, "avd dma-buf");

int
apple_avd_set_dmabuf(const struct avd_dmabuf_ops *ops)
{

	sx_xlock(&avd_dmabuf_lock);
	avd_dmabuf = ops;
	sx_xunlock(&avd_dmabuf_lock);
	return (0);
}

/*
 * Without avddmabuf.ko, a buffer's descriptor is one of ours: it can be
 * mapped and given back to a stream here, but no GPU knows it.
 */
static fo_poll_t mem_poll;
static fo_stat_t mem_stat;
static fo_close_t mem_close;
static fo_fill_kinfo_t mem_kinfo;
static fo_mmap_t mem_mmap;

static const struct fileops mem_ops = {
	.fo_read = invfo_rdwr,
	.fo_write = invfo_rdwr,
	.fo_truncate = invfo_truncate,
	.fo_ioctl = invfo_ioctl,
	.fo_poll = mem_poll,
	.fo_kqfilter = invfo_kqfilter,
	.fo_stat = mem_stat,
	.fo_close = mem_close,
	.fo_chmod = invfo_chmod,
	.fo_chown = invfo_chown,
	.fo_sendfile = invfo_sendfile,
	.fo_fill_kinfo = mem_kinfo,
	.fo_mmap = mem_mmap,
	.fo_flags = DFLAG_PASSABLE,
};

static int
mem_close(struct file *fp, struct thread *td __unused)
{
	struct avd_mem *m = fp->f_data;

	fp->f_ops = &badfileops;
	fp->f_data = NULL;
	avd_mem_rele(m);
	return (0);
}

/* (nobody else uses it: it is always ready) */
static int
mem_poll(struct file *fp __unused, int events, struct ucred *cred __unused,
    struct thread *td __unused)
{

	return (events & (POLLIN | POLLRDNORM | POLLOUT | POLLWRNORM));
}

static int
mem_stat(struct file *fp, struct stat *sb, struct ucred *cred __unused)
{

	memset(sb, 0, sizeof(*sb));
	sb->st_mode = S_IFREG;
	sb->st_size = ((struct avd_mem *)fp->f_data)->size;
	return (0);
}

static int
mem_kinfo(struct file *fp __unused, struct kinfo_file *kif,
    struct filedesc *fdp __unused)
{

	kif->kf_type = KF_TYPE_UNKNOWN;
	return (0);
}

static int
mem_mmap(struct file *fp, vm_map_t map, vm_offset_t *addr, vm_size_t size,
    vm_prot_t prot, vm_prot_t cap_maxprot, int flags, vm_ooffset_t foff,
    struct thread *td)
{
	struct avd_mem *m = fp->f_data;
	vm_prot_t maxprot;
	int error;

	maxprot = (VM_PROT_READ | VM_PROT_WRITE) & cap_maxprot;
	if ((flags & MAP_SHARED) == 0 || (prot & ~maxprot) != 0)
		return (EACCES);
	if (foff < 0 || foff > m->size || round_page(size) > m->size - foff)
		return (EINVAL);
	vm_object_reference(m->obj);
	error = vm_mmap_object(map, addr, size, prot, maxprot, flags, m->obj,
	    foff, FALSE, td);
	if (error != 0)
		vm_object_deallocate(m->obj);
	return (error);
}

static int
mem_export(struct avd_mem *m, int flags, int *fdp)
{
	struct file *fp;
	int error;

	error = falloc(curthread, &fp, fdp, flags & O_CLOEXEC);
	if (error != 0)
		return (error);
	avd_mem_hold(m);
	finit(fp, FREAD | FWRITE, DTYPE_NONE, m, &mem_ops);
	fdrop(fp, curthread);
	return (0);
}

static int
mem_import(int fd, struct avd_mem **mp)
{
	struct file *fp;
	int error;

	if ((error = fget(curthread, fd, &cap_mmap_rights, &fp)) != 0)
		return (error);
	if (fp->f_ops == &mem_ops) {
		*mp = fp->f_data;
		avd_mem_hold(*mp);
	} else
		error = EINVAL;
	fdrop(fp, curthread);
	return (error);
}

/* --- requests --- */

static fo_ioctl_t req_ioctl;
static fo_poll_t req_poll;
static fo_stat_t req_stat;
static fo_close_t req_close;
static fo_fill_kinfo_t req_kinfo;

static const struct fileops req_ops = {
	.fo_read = invfo_rdwr,
	.fo_write = invfo_rdwr,
	.fo_truncate = invfo_truncate,
	.fo_ioctl = req_ioctl,
	.fo_poll = req_poll,
	.fo_kqfilter = invfo_kqfilter,
	.fo_stat = req_stat,
	.fo_close = req_close,
	.fo_chmod = invfo_chmod,
	.fo_chown = invfo_chown,
	.fo_sendfile = invfo_sendfile,
	.fo_fill_kinfo = req_kinfo,
	.fo_flags = DFLAG_PASSABLE,
};

static void
req_rele(struct request *r)
{

	sx_assert(&r->v->lock, SA_XLOCKED);
	if (--r->refs != 0)
		return;
	r->v->nrequests--;
	avd_picture_free(r->p);
	seldrain(&r->sel);
	free(r, M_APPLEAVD);
}

/* As new: its buffer is the program's again, its controls are gone. */
static void
req_clear(struct request *r)
{

	if (r->buf != NULL) {
		if (r->buf->state == BUF_REQUEST)
			r->buf->state = BUF_IDLE;
		r->buf->req = NULL;
		r->buf = NULL;
	}
	r->s = NULL;
	avd_picture_free(r->p);
	r->p = NULL;
	r->has = 0;
	r->state = REQ_IDLE;
}

/*
 * Without v->lock: another thread may close the descriptor at once, and
 * req_close() takes it.
 */
static int
req_alloc(struct avd_v4l2 *v, struct thread *td, int *fdp)
{
	struct request *r;
	struct file *fp;
	int error;

	sx_xlock(&v->lock);
	error = v->stop ? ENXIO : v->nrequests >= 1024 ? ENOMEM : 0;
	if (error == 0)
		v->nrequests++;
	sx_xunlock(&v->lock);
	if (error != 0)
		return (error);
	error = falloc(td, &fp, fdp, O_CLOEXEC);
	if (error != 0) {
		sx_xlock(&v->lock);
		v->nrequests--;
		sx_xunlock(&v->lock);
		return (error);
	}
	r = malloc(sizeof(*r), M_APPLEAVD, M_WAITOK | M_ZERO);
	r->v = v;
	r->refs = 1;
	finit(fp, FREAD | FWRITE, DTYPE_NONE, r, &req_ops);
	fdrop(fp, td);
	return (0);
}

/* The request of a descriptor; *fpp is to be dropped (without v->lock). */
static int
req_get(struct avd_v4l2 *v, struct thread *td, int fd, struct file **fpp,
    struct request **rp)
{
	struct file *fp;
	int error;

	error = fget(td, fd, &cap_ioctl_rights, &fp);
	if (error != 0)
		return (error);
	if (fp->f_ops != &req_ops ||
	    ((struct request *)fp->f_data)->v != v) {
		fdrop(fp, td);
		return (EINVAL);
	}
	*fpp = fp;
	*rp = fp->f_data;
	return (0);
}

static int
req_close(struct file *fp, struct thread *td __unused)
{
	struct request *r = fp->f_data;
	struct avd_v4l2 *v = r->v;

	fp->f_ops = &badfileops;
	fp->f_data = NULL;
	sx_xlock(&v->lock);
	/* (one that is queued is still decoded) */
	if (r->state != REQ_QUEUED)
		req_clear(r);
	req_rele(r);
	sx_xunlock(&v->lock);
	return (0);
}

static int
req_poll(struct file *fp, int events, struct ucred *cred __unused,
    struct thread *td)
{
	struct request *r = fp->f_data;
	int revents;

	sx_xlock(&r->v->lock);
	revents = 0;
	if (r->state == REQ_DONE)
		revents = events & POLLPRI;
	else if (r->state == REQ_IDLE)
		revents = POLLERR;
	if (revents == 0)
		selrecord(td, &r->sel);
	sx_xunlock(&r->v->lock);
	return (revents);
}

static int
req_stat(struct file *fp __unused, struct stat *sb,
    struct ucred *cred __unused)
{

	memset(sb, 0, sizeof(*sb));
	sb->st_mode = S_IFCHR;
	return (0);
}

static int
req_kinfo(struct file *fp __unused, struct kinfo_file *kif,
    struct filedesc *fdp __unused)
{

	kif->kf_type = KF_TYPE_UNKNOWN;
	return (0);
}

static int
req_ioctl(struct file *fp, u_long cmd, void *data __unused,
    struct ucred *cred __unused, struct thread *td __unused)
{
	struct request *r = fp->f_data;
	struct avd_v4l2 *v = r->v;
	int error;

	error = 0;
	sx_xlock(&v->lock);
	switch (cmd) {
	case MEDIA_REQUEST_IOC_QUEUE:
		if (r->state != REQ_IDLE)
			error = EBUSY;
		else if (r->buf == NULL)
			error = ENOENT;
		else if (v->stop)
			error = ENXIO;
		else {
			r->state = REQ_QUEUED;
			r->refs++;
			r->buf->state = BUF_QUEUED;
			TAILQ_INSERT_TAIL(&r->s->out.queued, r->buf, link);
			TAILQ_INSERT_TAIL(&v->requests, r, link);
			wakeup(&v->requests);
		}
		break;
	case MEDIA_REQUEST_IOC_REINIT:
		if (r->state == REQ_QUEUED)
			error = EBUSY;
		else
			req_clear(r);
		break;
	default:
		error = ENOTTY;
		break;
	}
	sx_xunlock(&v->lock);
	return (error);
}

/* A queued request over: its OUTPUT buffer back, with an error or not. */
static void
req_finish(struct request *r, bool error)
{
	struct stream *s = r->s;
	struct buf *b = r->buf;

	if (b != NULL) {
		b->state = BUF_DONE;
		b->error = error;
		b->sequence = s->out.sequence++;
		b->req = NULL;
		TAILQ_INSERT_TAIL(&s->out.done, b, link);
		r->buf = NULL;
	}
	if (s != NULL)
		selwakeup(&s->sel);
	r->s = NULL;
	r->state = REQ_DONE;
	selwakeup(&r->sel);
	wakeup(s);
	req_rele(r);
}

/* --- controls --- */

static struct avd_picture *
picture_alloc(void)
{

	return (malloc(sizeof(struct avd_picture), M_APPLEAVD, M_WAITOK |
	    M_ZERO));
}

struct control {
	uint32_t	id, type, flags;
	uint32_t	elem, most;	/* an element's bytes, how many */
	u_int		has;
	int64_t		value;		/* a menu's only one */
	size_t		at;		/* in struct avd_picture; not arrays' */
	const char	*name;
};
#define	AT(member)	offsetof(struct avd_picture, member)
static const struct control controls[] = {
	{ V4L2_CID_STATELESS_HEVC_SPS, V4L2_CTRL_TYPE_HEVC_SPS, 0,
	    sizeof(struct v4l2_ctrl_hevc_sps), 1, HAS_SPS, 0, AT(hevc.sps),
	    "HEVC Sequence Parameter Set" },
	{ V4L2_CID_STATELESS_HEVC_PPS, V4L2_CTRL_TYPE_HEVC_PPS, 0,
	    sizeof(struct v4l2_ctrl_hevc_pps), 1, HAS_PPS, 0, AT(hevc.pps),
	    "HEVC Picture Parameter Set" },
	{ V4L2_CID_STATELESS_HEVC_SLICE_PARAMS,
	    V4L2_CTRL_TYPE_HEVC_SLICE_PARAMS, V4L2_CTRL_FLAG_DYNAMIC_ARRAY,
	    sizeof(struct v4l2_ctrl_hevc_slice_params), MAX_SLICES,
	    HAS_SLICES, 0, 0, "HEVC Slice Parameters" },
	{ V4L2_CID_STATELESS_HEVC_SCALING_MATRIX,
	    V4L2_CTRL_TYPE_HEVC_SCALING_MATRIX, 0,
	    sizeof(struct v4l2_ctrl_hevc_scaling_matrix), 1, HAS_SCALING, 0,
	    AT(hevc.scaling), "HEVC Scaling Matrix" },
	{ V4L2_CID_STATELESS_HEVC_DECODE_PARAMS,
	    V4L2_CTRL_TYPE_HEVC_DECODE_PARAMS, 0,
	    sizeof(struct v4l2_ctrl_hevc_decode_params), 1, HAS_DECODE, 0,
	    AT(hevc.decode), "HEVC Decode Parameters" },
	{ V4L2_CID_STATELESS_HEVC_DECODE_MODE, V4L2_CTRL_TYPE_MENU, 0, 4, 1,
	    0, V4L2_STATELESS_HEVC_DECODE_MODE_FRAME_BASED, 0,
	    "HEVC Decode Mode" },
	{ V4L2_CID_STATELESS_HEVC_START_CODE, V4L2_CTRL_TYPE_MENU, 0, 4, 1,
	    0, V4L2_STATELESS_HEVC_START_CODE_NONE, 0, "HEVC Start Code" },
	{ V4L2_CID_STATELESS_HEVC_ENTRY_POINT_OFFSETS, V4L2_CTRL_TYPE_U32,
	    V4L2_CTRL_FLAG_DYNAMIC_ARRAY, 4, MAX_ENTRIES, HAS_ENTRIES, 0, 0,
	    "HEVC Entry Point Offsets" },
	/* (a frame at a time: the slices' own parameters aren't asked for) */
	{ V4L2_CID_STATELESS_H264_DECODE_MODE, V4L2_CTRL_TYPE_MENU, 0, 4, 1,
	    0, V4L2_STATELESS_H264_DECODE_MODE_FRAME_BASED, 0,
	    "H264 Decode Mode" },
	{ V4L2_CID_STATELESS_H264_START_CODE, V4L2_CTRL_TYPE_MENU, 0, 4, 1,
	    0, V4L2_STATELESS_H264_START_CODE_ANNEX_B, 0, "H264 Start Code" },
	{ V4L2_CID_STATELESS_H264_SPS, V4L2_CTRL_TYPE_H264_SPS, 0,
	    sizeof(struct v4l2_ctrl_h264_sps), 1, HAS_H264_SPS, 0,
	    AT(h264.sps), "H264 Sequence Parameter Set" },
	{ V4L2_CID_STATELESS_H264_PPS, V4L2_CTRL_TYPE_H264_PPS, 0,
	    sizeof(struct v4l2_ctrl_h264_pps), 1, HAS_H264_PPS, 0,
	    AT(h264.pps), "H264 Picture Parameter Set" },
	{ V4L2_CID_STATELESS_H264_SCALING_MATRIX,
	    V4L2_CTRL_TYPE_H264_SCALING_MATRIX, 0,
	    sizeof(struct v4l2_ctrl_h264_scaling_matrix), 1,
	    HAS_H264_SCALING, 0, AT(h264.scaling), "H264 Scaling Matrix" },
	{ V4L2_CID_STATELESS_H264_DECODE_PARAMS,
	    V4L2_CTRL_TYPE_H264_DECODE_PARAMS, 0,
	    sizeof(struct v4l2_ctrl_h264_decode_params), 1, HAS_H264_DECODE,
	    0, AT(h264.decode), "H264 Decode Parameters" },
	{ V4L2_CID_STATELESS_VP9_FRAME, V4L2_CTRL_TYPE_VP9_FRAME, 0,
	    sizeof(struct v4l2_ctrl_vp9_frame), 1, HAS_VP9_FRAME, 0,
	    AT(vp9.frame), "VP9 Frame Decode Parameters" },
	{ V4L2_CID_STATELESS_VP9_COMPRESSED_HDR,
	    V4L2_CTRL_TYPE_VP9_COMPRESSED_HDR, 0,
	    sizeof(struct v4l2_ctrl_vp9_compressed_hdr), 1, HAS_VP9_HDR, 0,
	    AT(vp9.hdr), "VP9 Probabilities Updates" },
	/* (film grain isn't the decoder's: a program without it is told so) */
	{ V4L2_CID_STATELESS_AV1_SEQUENCE, V4L2_CTRL_TYPE_AV1_SEQUENCE, 0,
	    sizeof(struct v4l2_ctrl_av1_sequence), 1, HAS_AV1_SEQ, 0,
	    AT(av1.seq), "AV1 Sequence Parameters" },
	{ V4L2_CID_STATELESS_AV1_TILE_GROUP_ENTRY,
	    V4L2_CTRL_TYPE_AV1_TILE_GROUP_ENTRY, V4L2_CTRL_FLAG_DYNAMIC_ARRAY,
	    sizeof(struct v4l2_ctrl_av1_tile_group_entry),
	    V4L2_AV1_MAX_TILE_COUNT, HAS_AV1_TILES, 0, 0,
	    "AV1 Tile Group Entry" },
	{ V4L2_CID_STATELESS_AV1_FRAME, V4L2_CTRL_TYPE_AV1_FRAME, 0,
	    sizeof(struct v4l2_ctrl_av1_frame), 1, HAS_AV1_FRAME, 0,
	    AT(av1.frame), "AV1 Frame Parameters" },
};
#undef AT

static const struct control *
control_find(uint32_t id)
{
	u_int i;

	for (i = 0; i < nitems(controls); i++)
		if (controls[i].id == id)
			return (&controls[i]);
	return (NULL);
}

static int
control_query(struct v4l2_query_ext_ctrl *q)
{
	const struct control *c;
	uint32_t id = q->id & V4L2_CTRL_ID_MASK, next = 0;
	u_int i;

	if (q->id & (V4L2_CTRL_FLAG_NEXT_CTRL | V4L2_CTRL_FLAG_NEXT_COMPOUND)) {
		/* the lowest one above it */
		for (i = 0; i < nitems(controls); i++)
			if (controls[i].id > id &&
			    (next == 0 || controls[i].id < next))
				next = controls[i].id;
		id = next;
	}
	if ((c = control_find(id)) == NULL)
		return (EINVAL);
	memset(q, 0, sizeof(*q));
	q->id = c->id;
	q->type = c->type;
	strlcpy(q->name, c->name, sizeof(q->name));
	q->flags = c->flags;
	q->elem_size = c->elem;
	q->elems = 1;
	if (c->type == V4L2_CTRL_TYPE_MENU)
		q->minimum = q->maximum = q->default_value = c->value;
	else
		q->flags |= V4L2_CTRL_FLAG_HAS_PAYLOAD;
	if (c->flags & V4L2_CTRL_FLAG_DYNAMIC_ARRAY) {
		q->elems = 0;
		q->nr_of_dims = 1;
		q->dims[0] = c->most;
	}
	return (0);
}

static void	stream_format(struct stream *s, uint32_t w, uint32_t h);

/* An SPS or, in VP9, a frame (HAS_SEQUENCE); c->has says which. */
union sps {
	struct v4l2_ctrl_hevc_sps	hevc;
	struct v4l2_ctrl_h264_sps	h264;
	struct v4l2_ctrl_vp9_frame	vp9;
	struct v4l2_ctrl_av1_sequence	av1;
};

static int
sps_check(struct stream *s, const struct control *c, const union sps *sps)
{
	int error;

	switch (c->has) {
	case HAS_SPS:
		error = avd_hevc_check_sps(&s->ctx, &sps->hevc);
		break;
	case HAS_H264_SPS:
		error = avd_h264_check_sps(&s->ctx, &sps->h264);
		break;
	case HAS_AV1_SEQ:
		error = avd_av1_check_sequence(&s->ctx, &sps->av1);
		break;
	default:
		error = avd_vp9_check_frame(&s->ctx, &sps->vp9);
		break;
	}
	return (error != 0 ? EINVAL : 0);
}

/* CAPTURE's depth is the SPS's; it can't change under buffers. */
static int
control_sps(struct stream *s, const struct control *c, const union sps *sps)
{
	uint32_t chroma, depth;
	enum avd_codec codec;
	bool sized;

	if (sps_check(s, c, sps) != 0)
		return (EINVAL);
	switch (c->has) {
	case HAS_SPS:
		codec = AVD_CODEC_HEVC;
		depth = 8 + sps->hevc.bit_depth_luma_minus8;
		chroma = sps->hevc.chroma_format_idc;
		sized = sps->hevc.pic_width_in_luma_samples != 0;
		break;
	case HAS_H264_SPS:
		codec = AVD_CODEC_H264;
		depth = 8 + sps->h264.bit_depth_luma_minus8;
		chroma = sps->h264.chroma_format_idc;
		sized = sps->h264.pic_width_in_mbs_minus1 != 0;
		break;
	case HAS_AV1_SEQ:
		/* (its check takes 4:2:0 only, as VP9's) */
		codec = AVD_CODEC_AV1;
		depth = sps->av1.bit_depth;
		chroma = 1;
		sized = true;
		break;
	default:
		codec = AVD_CODEC_VP9;
		depth = sps->vp9.bit_depth;
		chroma = 1;
		sized = true;
		break;
	}
	/* (4:2:0 only: NV12 and P010) */
	if (sized && chroma != 1)
		return (EINVAL);
	/* another codec's says nothing about this stream */
	if (codec != s->ctx.codec)
		return (0);
	if (depth != s->depth) {
		if (s->cap.nbufs != 0)
			return (EBUSY);
		s->depth = depth;
		stream_format(s, s->dec_w, s->dec_h);
	}
	s->depth_known = true;
	return (0);
}

/* The program's value into p; what p had of an array is freed. */
static int
control_set(struct avd_picture *pic, u_int *has, const struct control *c,
    const struct v4l2_ext_control *x)
{
	struct avd_hevc_picture *p = &pic->hevc;
	void *data;
	uint32_t n;
	int error;

	if (c->type == V4L2_CTRL_TYPE_MENU)
		return (x->value == c->value ? 0 : EINVAL);
	if ((c->flags & V4L2_CTRL_FLAG_DYNAMIC_ARRAY) == 0) {
		if (x->size < c->elem)
			return (ENOSPC);
		if ((error = copyin(x->ptr, (char *)pic + c->at,
		    c->elem)) == 0)
			*has |= c->has;
		return (error);
	}
	n = x->size / c->elem;
	if (n == 0 || n > c->most || x->size % c->elem != 0)
		return (EINVAL);
	data = mallocarray(n, c->elem, M_APPLEAVD, M_WAITOK);
	if ((error = copyin(x->ptr, data, (size_t)n * c->elem)) != 0) {
		free(data, M_APPLEAVD);
		return (error);
	}
	if (c->has == HAS_SLICES) {
		free(p->slices, M_APPLEAVD);
		p->slices = data;
		p->num_slices = n;
	} else if (c->has == HAS_AV1_TILES) {
		free(pic->av1.tiles, M_APPLEAVD);
		pic->av1.tiles = data;
		pic->av1.num_tiles = n;
	} else {
		free(p->entry_points, M_APPLEAVD);
		p->entry_points = data;
		p->num_entry_points = n;
	}
	*has |= c->has;
	return (0);
}

static int
controls_ioctl(struct stream *s, u_long cmd, struct v4l2_ext_controls *a,
    struct request *r)
{
	struct avd_picture *p;
	union sps sps;
	const struct control *c;
	struct v4l2_ext_control x;
	u_int has, i, *hasp;
	int error;

	if (a->count > 64)
		return (EINVAL);
	if (r != NULL) {
		if (r->state != REQ_IDLE)
			return (EBUSY);
		if (r->s != NULL && r->s != s)
			return (EINVAL);
		if (cmd != VIDIOC_S_EXT_CTRLS)
			return (EACCES);
		r->s = s;
		if (r->p == NULL)
			r->p = picture_alloc();
		p = r->p;
		hasp = &r->has;
	} else {
		p = s->cur;
		has = 0;
		hasp = &has;
	}
	for (i = 0; i < a->count; i++) {
		a->error_idx = i;
		if ((error = copyin(&a->controls[i], &x, sizeof(x))) != 0)
			return (error);
		if ((c = control_find(x.id)) == NULL)
			return (EINVAL);
		if (cmd == VIDIOC_G_EXT_CTRLS) {
			if (c->type != V4L2_CTRL_TYPE_MENU)
				return (EACCES);
			x.value = c->value;
			if ((error = copyout(&x, &a->controls[i],
			    sizeof(x))) != 0)
				return (error);
			continue;
		}
		if (c->has & HAS_SEQUENCE) {
			if (x.size < c->elem)
				return (ENOSPC);
			if ((error = copyin(x.ptr, &sps, c->elem)) != 0)
				return (error);
			/* (one in a request counts when it is decoded) */
			if (cmd == VIDIOC_TRY_EXT_CTRLS || r != NULL)
				error = sps_check(s, c, &sps);
			else
				error = control_sps(s, c, &sps);
			if (error != 0)
				return (error);
			if (cmd != VIDIOC_TRY_EXT_CTRLS) {
				memcpy((char *)p + c->at, &sps, c->elem);
				*hasp |= c->has;
			}
			continue;
		}
		if (cmd == VIDIOC_TRY_EXT_CTRLS)
			continue;
		if ((error = control_set(p, hasp, c, &x)) != 0)
			return (error);
	}
	a->error_idx = a->count;
	return (0);
}

/* A request's controls become the current ones: those are decoded with. */
static void
controls_apply(struct stream *s, struct request *r)
{
	struct avd_hevc_picture *cur, *p;
	const struct control *c;
	u_int i;

	if (r->p == NULL)
		return;
	for (i = 0; i < nitems(controls); i++) {
		c = &controls[i];
		if ((r->has & c->has) != 0 &&
		    (c->flags & V4L2_CTRL_FLAG_DYNAMIC_ARRAY) == 0)
			memcpy((char *)s->cur + c->at, (char *)r->p + c->at,
			    c->elem);
	}
	cur = &s->cur->hevc;
	p = &r->p->hevc;
	if (r->has & HAS_SLICES) {
		free(cur->slices, M_APPLEAVD);
		cur->slices = p->slices;
		cur->num_slices = p->num_slices;
		p->slices = NULL;
	}
	if (r->has & HAS_AV1_TILES) {
		free(s->cur->av1.tiles, M_APPLEAVD);
		s->cur->av1.tiles = r->p->av1.tiles;
		s->cur->av1.num_tiles = r->p->av1.num_tiles;
		r->p->av1.tiles = NULL;
	}
	/* (entry points of another picture would be wrong for this one) */
	free(cur->entry_points, M_APPLEAVD);
	cur->entry_points = p->entry_points;
	cur->num_entry_points = p->num_entry_points;
	p->entry_points = NULL;
	r->has = 0;
}

/* --- decoding --- */

/* The first request that can be decoded: its stream has a place for it. */
static struct request *
next_request(struct avd_v4l2 *v)
{
	struct request *r;

	TAILQ_FOREACH(r, &v->requests, link)
		if (r->s->out.streaming && r->s->cap.streaming &&
		    !TAILQ_EMPTY(&r->s->cap.queued))
			return (r);
	return (NULL);
}

/*
 * A reference's time stamp into the number of a CAPTURE buffer.  One that
 * isn't there gets a number no picture has, which the codec files take for
 * the picture itself.
 */
static uint64_t
find_reference(const struct stream *s, uint64_t stamp)
{
	const struct buf *b;
	u_int i;

	for (i = 0; i < s->cap.nbufs; i++) {
		b = &s->cap.buf[i];
		if (b->exists && s->ctx.pictures[i].valid &&
		    v4l2_timeval_to_ns(&b->stamp) == stamp)
			return (i);
	}
	return (AVD_PICTURES);
}

static void
find_references(struct stream *s)
{
	struct v4l2_ctrl_h264_decode_params *h264 = &s->cur->h264.decode;
	struct v4l2_ctrl_hevc_decode_params *hevc = &s->cur->hevc.decode;
	struct v4l2_ctrl_vp9_frame *vp9 = &s->cur->vp9.frame;
	struct v4l2_ctrl_av1_frame *av1 = &s->cur->av1.frame;
	u_int i;

	if (s->ctx.codec == AVD_CODEC_AV1) {
		for (i = 0; i < nitems(av1->reference_frame_ts); i++)
			av1->reference_frame_ts[i] = find_reference(s,
			    av1->reference_frame_ts[i]);
		return;
	}
	if (s->ctx.codec == AVD_CODEC_VP9) {
		vp9->last_frame_ts = find_reference(s, vp9->last_frame_ts);
		vp9->golden_frame_ts = find_reference(s, vp9->golden_frame_ts);
		vp9->alt_frame_ts = find_reference(s, vp9->alt_frame_ts);
		return;
	}
	if (s->ctx.codec == AVD_CODEC_H264) {
		for (i = 0; i < V4L2_H264_NUM_DPB_ENTRIES; i++)
			if (h264->dpb[i].flags & V4L2_H264_DPB_ENTRY_FLAG_VALID)
				h264->dpb[i].reference_ts = find_reference(s,
				    h264->dpb[i].reference_ts);
		return;
	}
	for (i = 0; i < hevc->num_active_dpb_entries &&
	    i < V4L2_HEVC_DPB_ENTRIES_NUM_MAX; i++)
		hevc->dpb[i].timestamp = find_reference(s,
		    hevc->dpb[i].timestamp);
}

/* r decoded, without v->lock while the decoder works. */
static void
decode_one(struct avd_v4l2 *v, struct request *r)
{
	struct stream *s = r->s;
	struct avd_decoded_buffer *pic;
	struct buf *c, *o = r->buf;
	int error;

	TAILQ_REMOVE(&v->requests, r, link);
	TAILQ_REMOVE(&s->out.queued, o, link);
	c = TAILQ_FIRST(&s->cap.queued);
	TAILQ_REMOVE(&s->cap.queued, c, link);
	o->state = c->state = BUF_ACTIVE;
	c->stamp = o->stamp;

	pic = &s->ctx.pictures[c->index];
	pic->valid = false;
	pic->base.vb.vb2_buf.addr = c->mem->iova;
	pic->base.vb.vb2_buf.size = s->ctx.picture_size;

	controls_apply(s, r);
	find_references(s);
	s->cur->hevc.payload = s->cur->h264.payload = o->used;
	s->cur->vp9.payload = s->cur->av1.payload = o->used;
	s->ctx.coded.cpu = o->mem->va;
	s->ctx.coded.addr = o->mem->iova;
	s->ctx.coded.size = o->size;
	error = 0;
	/* (the codec files check the rest) */
	if (s->ctx.codec == AVD_CODEC_HEVC &&
	    (s->cur->hevc.num_slices == 0 || s->cur->hevc.slices == NULL ||
	    8 + s->cur->hevc.sps.bit_depth_luma_minus8 != s->depth))
		error = EINVAL;
	if (error == 0) {
		s->running = true;
		sx_xunlock(&v->lock);
		error = avd_decode(v->sc, &s->ctx, s->cur, pic, NULL);
		sx_xlock(&v->lock);
		s->running = false;
	}
	memset(&s->ctx.coded, 0, sizeof(s->ctx.coded));

	c->state = BUF_DONE;
	c->error = error != 0;
	c->used = avd_ctx_plain(&s->ctx);
	c->sequence = s->cap.sequence++;
	TAILQ_INSERT_TAIL(&s->cap.done, c, link);
	req_finish(r, error != 0);
}

static void
decode_thread(void *arg)
{
	struct avd_v4l2 *v = arg;
	struct request *r;

	sx_xlock(&v->lock);
	while (!v->stop) {
		if ((r = next_request(v)) != NULL)
			decode_one(v, r);
		else
			(void)sx_sleep(&v->requests, &v->lock, 0, "avdreq", 0);
	}
	v->td = NULL;
	wakeup(&v->td);
	sx_xunlock(&v->lock);
	kthread_exit();
}

/* --- formats --- */

static struct queue *
queue_of(struct stream *s, uint32_t type)
{

	if (type == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE)
		return (&s->out);
	if (type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE)
		return (&s->cap);
	return (NULL);
}

/* OUTPUT's formats: the codecs. */
static const struct {
	uint32_t	fourcc, max;
	enum avd_codec	codec;
	const char	*name;
} coded[] = {
	{ V4L2_PIX_FMT_HEVC_SLICE, MAX_SIZE, AVD_CODEC_HEVC,
	    "HEVC Parsed Slice Data" },
	{ V4L2_PIX_FMT_H264_SLICE, MAX_SIZE_H264, AVD_CODEC_H264,
	    "H.264 Parsed Slice Data" },
	{ V4L2_PIX_FMT_VP9_FRAME, MAX_SIZE_VP9, AVD_CODEC_VP9, "VP9 Frame" },
	{ V4L2_PIX_FMT_AV1_FRAME, MAX_SIZE, AVD_CODEC_AV1, "AV1 Frame" },
};

/* A codec's index there, and a format's (without one like it: the first). */
static u_int
coded_now(const struct stream *s)
{

	u_int i;

	for (i = 0; i < nitems(coded); i++)
		if (coded[i].codec == s->ctx.codec)
			return (i);
	return (0);
}

static u_int
coded_find(uint32_t fourcc)
{
	u_int i;

	for (i = 0; i < nitems(coded); i++)
		if (coded[i].fourcc == fourcc)
			return (i);
	return (0);
}

/* The decoded size: at least the coded one, in the decoder's steps. */
static void
decoded_size(const struct stream *s, uint32_t *w, uint32_t *h)
{
	uint32_t max = coded[coded_now(s)].max;

	*w = MIN(MAX(*w, s->coded_w), max);
	*h = MIN(MAX(*h, s->coded_h), max);
	*w = roundup2(MAX(*w, MIN_SIZE), 64);
	*h = roundup2(MAX(*h, MIN_SIZE), 16);
}

static void
stream_format(struct stream *s, uint32_t w, uint32_t h)
{

	decoded_size(s, &w, &h);
	s->dec_w = w;
	s->dec_h = h;
	/* (the codec's own memory is of the old size) */
	avd_codec_close(&s->ctx);
	avd_ctx_format(&s->ctx, s->coded_w, s->coded_h, w, h, s->depth);
}

static uint32_t
capture_fourcc(const struct stream *s)
{

	return (s->depth > 8 ? V4L2_PIX_FMT_P010 : V4L2_PIX_FMT_NV12);
}

static void
fill_format(struct stream *s, struct v4l2_format *f)
{
	struct v4l2_pix_format_mplane *p = &f->fmt.pix_mp;
	const struct v4l2_pix_format_mplane *col = &s->colors.fmt.pix_mp;
	bool out = f->type == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;

	memset(&f->fmt, 0, sizeof(f->fmt));
	p->num_planes = 1;
	p->field = V4L2_FIELD_NONE;
	p->colorspace = col->colorspace;
	p->ycbcr_enc = col->ycbcr_enc;
	p->quantization = col->quantization;
	p->xfer_func = col->xfer_func;
	if (out) {
		p->pixelformat = coded[coded_now(s)].fourcc;
		p->width = s->coded_w;
		p->height = s->coded_h;
		p->plane_fmt[0].sizeimage = s->coded_size;
	} else {
		p->pixelformat = capture_fourcc(s);
		p->width = s->dec_w;
		p->height = s->dec_h;
		p->plane_fmt[0].bytesperline =
		    s->ctx.decoded_fmt.fmt.pix_mp.plane_fmt[0].bytesperline;
		p->plane_fmt[0].sizeimage = s->ctx.picture_size;
	}
}

static int
set_format(struct stream *s, struct v4l2_format *f, bool try)
{
	struct v4l2_pix_format_mplane *p = &f->fmt.pix_mp;
	uint32_t h = p->height, size = p->plane_fmt[0].sizeimage, w = p->width;
	uint32_t depth = s->depth, max, old_h, old_w, old_depth;
	u_int i;

	if (f->type == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE) {
		i = coded_find(p->pixelformat);
		max = coded[i].max;
		w = roundup2(MIN(MAX(w, MIN_SIZE), max), 64);
		h = roundup2(MIN(MAX(h, MIN_SIZE), max), 16);
		/* a coded picture is smaller than a plain one, or nearly */
		size = roundup2(MIN(MAX(size, w * h / 2), MAX_CODED),
		    PAGE_SIZE);
		if (try) {
			fill_format(s, f);
			p->pixelformat = coded[i].fourcc;
			p->width = w;
			p->height = h;
			p->plane_fmt[0].sizeimage = size;
			return (0);
		}
		if (w != s->coded_w || h != s->coded_h || i != coded_now(s)) {
			if (s->out.nbufs != 0 || s->cap.nbufs != 0)
				return (EBUSY);
		}
		s->colors = *f;
		s->coded_size = size;
		if (i != coded_now(s)) {
			/* (its memory goes while it is still known whose) */
			avd_codec_close(&s->ctx);
			s->ctx.codec = coded[i].codec;
			s->depth = 8;
			s->depth_known = false;
			s->coded_w = 0;		/* a new format below */
		}
		if (w != s->coded_w || h != s->coded_h) {
			s->coded_w = w;
			s->coded_h = h;
			stream_format(s, 0, 0);
		}
		fill_format(s, f);
		return (0);
	}
	/* the depth is the program's to choose until an SPS says it */
	if (!s->depth_known)
		depth = p->pixelformat == V4L2_PIX_FMT_P010 ? 10 : 8;
	decoded_size(s, &w, &h);
	if (s->cap.nbufs != 0) {
		/*
		 * It stays as it is until they are gone.  (Trying another one
		 * below ends the codec's memory, which VP9 decodes on with.)
		 */
		if (!try &&
		    (w != s->dec_w || h != s->dec_h || depth != s->depth))
			return (EBUSY);
	} else {
		old_w = s->dec_w;
		old_h = s->dec_h;
		old_depth = s->depth;
		s->depth = depth;
		stream_format(s, w, h);
		if (try) {
			fill_format(s, f);
			s->depth = old_depth;
			stream_format(s, old_w, old_h);
			return (0);
		}
	}
	fill_format(s, f);
	return (0);
}

static int
enum_format(struct stream *s, struct v4l2_fmtdesc *d)
{
	uint32_t index = d->index, type = d->type;

	if (queue_of(s, type) == NULL)
		return (EINVAL);
	memset(d, 0, sizeof(*d));
	d->index = index;
	d->type = type;
	if (type == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE) {
		if (index >= nitems(coded))
			return (EINVAL);
		d->flags = V4L2_FMT_FLAG_COMPRESSED;
		d->pixelformat = coded[index].fourcc;
		strlcpy(d->description, coded[index].name,
		    sizeof(d->description));
		return (0);
	}
	if (index >= (s->depth_known ? 1 : 2))
		return (EINVAL);
	d->pixelformat = s->depth_known ? capture_fourcc(s) : index == 0 ?
	    V4L2_PIX_FMT_NV12 : V4L2_PIX_FMT_P010;
	strlcpy(d->description, d->pixelformat == V4L2_PIX_FMT_NV12 ?
	    "Y/UV 4:2:0" : "10-bit Y/UV 4:2:0", sizeof(d->description));
	return (0);
}

static int
enum_sizes(struct v4l2_frmsizeenum *f)
{
	uint32_t format = f->pixel_format;
	u_int i = coded_find(format);

	if (f->index != 0 || format != coded[i].fourcc)
		return (EINVAL);
	memset(f, 0, sizeof(*f));
	f->pixel_format = format;
	/* a picture's own size: the buffers' is rounded up (set_format()) */
	f->type = V4L2_FRMSIZE_TYPE_CONTINUOUS;
	f->stepwise.min_width = f->stepwise.min_height = 1;
	f->stepwise.max_width = f->stepwise.max_height = coded[i].max;
	f->stepwise.step_width = f->stepwise.step_height = 1;
	return (0);
}

/* --- buffers --- */

static void
buf_free(struct buf *b)
{

	if (b->req != NULL) {
		b->req->buf = NULL;
		b->req->s = NULL;
	}
	if (b->mem != NULL)
		avd_mem_rele(b->mem);
	if (!b->output)
		b->s->ctx.pictures[b->index].valid = false;
	memset(b, 0, sizeof(*b));
}

/* All of a queue's buffers gone; EBUSY while one is queued. */
static int
bufs_free(struct queue *q)
{
	u_int i;

	if (q->streaming)
		return (EBUSY);
	for (i = 0; i < q->nbufs; i++)
		if (q->buf[i].state == BUF_ACTIVE)
			return (EBUSY);
	TAILQ_INIT(&q->queued);
	TAILQ_INIT(&q->done);
	for (i = 0; i < q->nbufs; i++)
		buf_free(&q->buf[i]);
	q->nbufs = 0;
	return (0);
}

/* count more buffers of size bytes; fewer if memory runs out. */
static int
bufs_add(struct stream *s, struct queue *q, uint32_t memory, uint32_t size,
    uint32_t *count)
{
	struct buf *b;
	u_int i, most;

	most = q == &s->out ? OUT_BUFS : CAP_BUFS;
	for (i = 0; i < *count && q->nbufs < most; i++) {
		b = &q->buf[q->nbufs];
		memset(b, 0, sizeof(*b));
		if (memory == V4L2_MEMORY_MMAP &&
		    (b->mem = avd_mem_alloc(s->v->sc, size)) == NULL)
			break;
		b->s = s;
		b->index = q->nbufs++;
		b->memory = memory;
		b->output = q == &s->out;
		b->size = size;
		b->exists = true;
	}
	if (i == 0 && *count != 0)
		return (ENOMEM);
	*count = i;
	return (0);
}

static uint32_t
queue_caps(const struct stream *s, const struct queue *q)
{

	return (V4L2_BUF_CAP_SUPPORTS_MMAP | V4L2_BUF_CAP_SUPPORTS_ORPHANED_BUFS |
	    (q == &s->out ? V4L2_BUF_CAP_SUPPORTS_REQUESTS :
	    V4L2_BUF_CAP_SUPPORTS_DMABUF));
}

static bool
memory_ok(const struct stream *s, const struct queue *q, uint32_t memory)
{

	return (memory == V4L2_MEMORY_MMAP || (memory == V4L2_MEMORY_DMABUF &&
	    q == &s->cap));
}

static int
request_buffers(struct stream *s, struct v4l2_requestbuffers *a)
{
	struct queue *q = queue_of(s, a->type);
	int error;

	if (q == NULL || !memory_ok(s, q, a->memory))
		return (EINVAL);
	if ((error = bufs_free(q)) != 0)
		return (error);
	a->capabilities = queue_caps(s, q);
	a->flags = 0;
	if (a->count == 0)
		return (0);
	return (bufs_add(s, q, a->memory, q == &s->out ? s->coded_size :
	    s->ctx.picture_size, &a->count));
}

static int
create_buffers(struct stream *s, struct v4l2_create_buffers *a)
{
	struct queue *q = queue_of(s, a->format.type);
	uint32_t least, size;

	if (q == NULL || !memory_ok(s, q, a->memory))
		return (EINVAL);
	a->capabilities = queue_caps(s, q);
	a->flags = 0;
	a->index = q->nbufs;
	if (a->count == 0)
		return (0);
	least = q == &s->out ? PAGE_SIZE : s->ctx.picture_size;
	size = a->format.fmt.pix_mp.plane_fmt[0].sizeimage;
	if (size == 0)
		size = q == &s->out ? s->coded_size : least;
	if (size < least || size > 256u << 20)
		return (EINVAL);
	return (bufs_add(s, q, a->memory, size, &a->count));
}

/* b as the program sees it; its one plane goes to a->m.planes. */
static int
buf_out(struct buf *b, struct v4l2_buffer *a)
{
	struct v4l2_plane pl;

	if (a->m.planes == NULL || a->length < 1)
		return (EINVAL);
	a->index = b->index;
	a->flags = V4L2_BUF_FLAG_TIMESTAMP_COPY;
	switch (b->state) {
	case BUF_REQUEST:
		a->flags |= V4L2_BUF_FLAG_IN_REQUEST;
		break;
	case BUF_QUEUED:
	case BUF_ACTIVE:
		a->flags |= V4L2_BUF_FLAG_QUEUED;
		break;
	case BUF_DONE:
		a->flags |= V4L2_BUF_FLAG_DONE;
		break;
	default:
		break;
	}
	if (b->error)
		a->flags |= V4L2_BUF_FLAG_ERROR;
	a->field = V4L2_FIELD_NONE;
	a->timestamp = b->stamp;
	a->sequence = b->sequence;
	a->memory = b->memory;
	a->bytesused = 0;
	a->reserved2 = 0;
	a->request_fd = 0;
	memset(&pl, 0, sizeof(pl));
	pl.bytesused = b->used;
	pl.length = b->size;
	if (b->memory == V4L2_MEMORY_MMAP)
		pl.m.mem_offset = (b->output ? 0 : CAP_OFFSET) +
		    b->index * PAGE_SIZE;
	else
		pl.m.fd = -1;
	a->length = 1;
	return (copyout(&pl, a->m.planes, sizeof(pl)));
}

static struct buf *
buf_find(struct queue *q, uint32_t index)
{

	return (q != NULL && index < q->nbufs ? &q->buf[index] : NULL);
}

static int
queue_buffer(struct stream *s, struct v4l2_buffer *a, struct request *r)
{
	struct queue *q = queue_of(s, a->type);
	struct buf *b = buf_find(q, a->index);
	struct avd_mem *m;
	struct v4l2_plane pl;
	int error;

	if (b == NULL || a->memory != b->memory || a->m.planes == NULL ||
	    a->length < 1)
		return (EINVAL);
	if (b->state != BUF_IDLE)
		return (EINVAL);
	if ((error = copyin(a->m.planes, &pl, sizeof(pl))) != 0)
		return (error);
	if (q == &s->out) {
		/* coded pictures only come with their parameters */
		if (r == NULL)
			return (EBADMSG);
		if (r->state != REQ_IDLE)
			return (EBUSY);
		if (r->buf != NULL || (r->s != NULL && r->s != s))
			return (EINVAL);
		if (pl.bytesused == 0 || pl.bytesused > b->size ||
		    pl.data_offset != 0)
			return (EINVAL);
		b->used = pl.bytesused;
		b->stamp = a->timestamp;
		b->error = false;
		b->state = BUF_REQUEST;
		b->req = r;
		r->buf = b;
		r->s = s;
		return (buf_out(b, a));
	}
	if (r != NULL)
		return (EINVAL);
	if (b->memory == V4L2_MEMORY_DMABUF) {
		sx_slock(&avd_dmabuf_lock);
		error = avd_dmabuf == NULL ? EINVAL :
		    avd_dmabuf->import(pl.m.fd, &m);
		if (error == EINVAL)
			error = mem_import(pl.m.fd, &m);
		sx_sunlock(&avd_dmabuf_lock);
		if (error != 0)
			return (error);
		if (m->sc != s->v->sc || m->size < s->ctx.picture_size) {
			avd_mem_rele(m);
			return (EINVAL);
		}
		if (b->mem != NULL)
			avd_mem_rele(b->mem);
		b->mem = m;
	}
	/* what it had is no reference any more */
	s->ctx.pictures[b->index].valid = false;
	b->used = 0;
	b->error = false;
	b->state = BUF_QUEUED;
	TAILQ_INSERT_TAIL(&q->queued, b, link);
	wakeup(&s->v->requests);
	return (buf_out(b, a));
}

static int
dequeue_buffer(struct stream *s, struct v4l2_buffer *a, bool wait)
{
	struct queue *q = queue_of(s, a->type);
	struct buf *b;
	int error;

	if (q == NULL)
		return (EINVAL);
	for (;;) {
		if (!q->streaming)
			return (EINVAL);
		if ((b = TAILQ_FIRST(&q->done)) != NULL)
			break;
		if (!wait)
			return (EAGAIN);
		error = sx_sleep(s, &s->v->lock, PCATCH, "avddq", 0);
		if (error != 0)
			return (error);
	}
	b->state = BUF_IDLE;
	if ((error = buf_out(b, a)) != 0) {
		b->state = BUF_DONE;
		return (error);
	}
	TAILQ_REMOVE(&q->done, b, link);
	return (0);
}

static int
export_buffer(struct stream *s, struct v4l2_exportbuffer *a)
{
	struct queue *q = queue_of(s, a->type);
	struct buf *b = buf_find(q, a->index);
	int error;

	if (b == NULL || a->plane != 0 || b->memory != V4L2_MEMORY_MMAP)
		return (EINVAL);
	sx_slock(&avd_dmabuf_lock);
	error = avd_dmabuf == NULL ? mem_export(b->mem, a->flags, &a->fd) :
	    avd_dmabuf->export(b->mem, a->flags, &a->fd);
	sx_sunlock(&avd_dmabuf_lock);
	return (error);
}

/* A queue stopped: every buffer is the program's again. */
static void
stream_off(struct stream *s, struct queue *q)
{
	struct avd_v4l2 *v = s->v;
	struct request *r, *tmp;
	u_int i;

	q->streaming = false;
	wakeup(s);
	while (s->running)
		(void)sx_sleep(s, &v->lock, 0, "avdoff", 0);
	if (q == &s->out)
		TAILQ_FOREACH_SAFE(r, &v->requests, link, tmp)
			if (r->s == s) {
				TAILQ_REMOVE(&v->requests, r, link);
				TAILQ_REMOVE(&q->queued, r->buf, link);
				req_finish(r, true);
			}
	TAILQ_INIT(&q->queued);
	TAILQ_INIT(&q->done);
	for (i = 0; i < q->nbufs; i++)
		if (q->buf[i].state != BUF_REQUEST)
			q->buf[i].state = BUF_IDLE;
	q->sequence = 0;
	selwakeup(&s->sel);
}

/* --- the video device --- */

static void
stream_dtor(void *arg)
{
	struct stream *s = arg;
	struct avd_v4l2 *v = s->v;

	sx_xlock(&v->lock);
	stream_off(s, &s->out);
	stream_off(s, &s->cap);
	(void)bufs_free(&s->out);
	(void)bufs_free(&s->cap);
	avd_codec_close(&s->ctx);
	avd_picture_free(s->cur);
	free(s->ctx.job.segments, M_APPLEAVD);
	free(s->out.buf, M_APPLEAVD);
	free(s->cap.buf, M_APPLEAVD);
	seldrain(&s->sel);
	v->opens--;
	sx_xunlock(&v->lock);
	free(s, M_APPLEAVD);
}

static int
video_open(struct cdev *cdev, int flags __unused, int type __unused,
    struct thread *td __unused)
{
	struct avd_v4l2 *v = cdev->si_drv1;
	struct stream *s;
	int error;

	s = malloc(sizeof(*s), M_APPLEAVD, M_WAITOK | M_ZERO);
	s->v = v;
	s->ctx.dev = v->avd;
	s->cur = picture_alloc();
	s->out.buf = mallocarray(OUT_BUFS, sizeof(struct buf), M_APPLEAVD,
	    M_WAITOK | M_ZERO);
	s->cap.buf = mallocarray(CAP_BUFS, sizeof(struct buf), M_APPLEAVD,
	    M_WAITOK | M_ZERO);
	TAILQ_INIT(&s->out.queued);
	TAILQ_INIT(&s->out.done);
	TAILQ_INIT(&s->cap.queued);
	TAILQ_INIT(&s->cap.done);
	s->coded_w = s->coded_h = MIN_SIZE;
	s->coded_size = 1 << 20;
	s->depth = 8;
	s->colors.fmt.pix_mp.colorspace = V4L2_COLORSPACE_REC709;
	stream_format(s, 0, 0);
	sx_xlock(&v->lock);
	if (v->stop) {
		sx_xunlock(&v->lock);
		error = ENXIO;
		v->opens++;		/* (the destructor's) */
	} else {
		v->opens++;
		sx_xunlock(&v->lock);
		error = devfs_set_cdevpriv(s, stream_dtor);
	}
	if (error != 0)
		stream_dtor(s);
	return (error);
}

static int
video_poll(struct cdev *cdev __unused, int events, struct thread *td)
{
	struct stream *s;
	int revents;

	if (devfs_get_cdevpriv((void **)&s) != 0)
		return (POLLERR);
	sx_xlock(&s->v->lock);
	revents = 0;
	if (!s->out.streaming && !s->cap.streaming)
		revents = POLLERR;
	if (!TAILQ_EMPTY(&s->cap.done))
		revents |= events & (POLLIN | POLLRDNORM);
	if (!TAILQ_EMPTY(&s->out.done))
		revents |= events & (POLLOUT | POLLWRNORM);
	if (revents == 0)
		selrecord(td, &s->sel);
	sx_xunlock(&s->v->lock);
	return (revents);
}

/* A buffer named by its offset, as VIDIOC_QUERYBUF gives it. */
static int
video_mmap(struct cdev *cdev __unused, vm_ooffset_t *offset, vm_size_t size,
    struct vm_object **objp, int prot)
{
	struct stream *s;
	struct buf *b;
	int error;

	if ((error = devfs_get_cdevpriv((void **)&s)) != 0)
		return (error);
	if (*offset < 0 || *offset > UINT32_MAX || (prot & PROT_EXEC) != 0)
		return (EINVAL);
	sx_xlock(&s->v->lock);
	b = buf_find(*offset >= CAP_OFFSET ? &s->cap : &s->out,
	    (*offset % CAP_OFFSET) / PAGE_SIZE);
	if (b == NULL || b->memory != V4L2_MEMORY_MMAP ||
	    size > b->mem->size)
		error = EINVAL;
	else {
		/* the mapping holds the pages, whatever becomes of b */
		vm_object_reference(b->mem->obj);
		*objp = b->mem->obj;
		*offset = 0;
	}
	sx_xunlock(&s->v->lock);
	return (error);
}

static int
video_ioctl(struct cdev *cdev __unused, u_long cmd, caddr_t data, int fflag,
    struct thread *td)
{
	struct stream *s;
	struct avd_v4l2 *v;
	struct file *fp = NULL;
	struct request *r = NULL;
	struct queue *q;
	struct buf *b;
	int error;

	if ((error = devfs_get_cdevpriv((void **)&s)) != 0)
		return (error);
	v = s->v;
	/* the request it is about */
	if ((cmd == VIDIOC_S_EXT_CTRLS || cmd == VIDIOC_G_EXT_CTRLS ||
	    cmd == VIDIOC_TRY_EXT_CTRLS) && ((struct v4l2_ext_controls *)
	    data)->which == V4L2_CTRL_WHICH_REQUEST_VAL)
		error = req_get(v, td, ((struct v4l2_ext_controls *)data)->
		    request_fd, &fp, &r);
	else if (cmd == VIDIOC_QBUF && (((struct v4l2_buffer *)data)->flags &
	    V4L2_BUF_FLAG_REQUEST_FD) != 0)
		error = req_get(v, td, ((struct v4l2_buffer *)data)->
		    request_fd, &fp, &r);
	if (error != 0)
		return (error);

	sx_xlock(&v->lock);
	switch (cmd) {
	case VIDIOC_QUERYCAP: {
		struct v4l2_capability *c = (struct v4l2_capability *)data;

		memset(c, 0, sizeof(*c));
		/* "avd" is what libva-v4l2-request knows it by */
		strlcpy(c->driver, "avd", sizeof(c->driver));
		strlcpy(c->card, "Apple Video Decoder", sizeof(c->card));
		snprintf(c->bus_info, sizeof(c->bus_info), "platform:%s",
		    device_get_nameunit(v->dev));
		c->version = 6 << 16 | 12 << 8;
		c->device_caps = V4L2_CAP_VIDEO_M2M_MPLANE | V4L2_CAP_STREAMING;
		c->capabilities = c->device_caps | V4L2_CAP_DEVICE_CAPS;
		break;
	}
	case VIDIOC_ENUM_FMT:
		error = enum_format(s, (struct v4l2_fmtdesc *)data);
		break;
	case VIDIOC_ENUM_FRAMESIZES:
		error = enum_sizes((struct v4l2_frmsizeenum *)data);
		break;
	case VIDIOC_G_FMT:
	case VIDIOC_S_FMT:
	case VIDIOC_TRY_FMT: {
		struct v4l2_format *f = (struct v4l2_format *)data;

		if (queue_of(s, f->type) == NULL)
			error = EINVAL;
		else if (cmd == VIDIOC_G_FMT)
			fill_format(s, f);
		else if (s->running && cmd == VIDIOC_S_FMT)
			error = EBUSY;
		else if (s->cap.nbufs != 0 && cmd == VIDIOC_TRY_FMT)
			fill_format(s, f);
		else
			error = set_format(s, f, cmd == VIDIOC_TRY_FMT);
		break;
	}
	case VIDIOC_REQBUFS:
		error = request_buffers(s, (struct v4l2_requestbuffers *)data);
		break;
	case VIDIOC_CREATE_BUFS:
		error = create_buffers(s, (struct v4l2_create_buffers *)data);
		break;
	case VIDIOC_QUERYBUF: {
		struct v4l2_buffer *a = (struct v4l2_buffer *)data;

		b = buf_find(queue_of(s, a->type), a->index);
		error = b == NULL ? EINVAL : buf_out(b, a);
		break;
	}
	case VIDIOC_QBUF:
		error = queue_buffer(s, (struct v4l2_buffer *)data, r);
		break;
	case VIDIOC_DQBUF:
		error = dequeue_buffer(s, (struct v4l2_buffer *)data,
		    (fflag & FNONBLOCK) == 0);
		break;
	case VIDIOC_EXPBUF:
		error = export_buffer(s, (struct v4l2_exportbuffer *)data);
		break;
	case VIDIOC_STREAMON:
	case VIDIOC_STREAMOFF:
		if ((q = queue_of(s, *(int *)data)) == NULL)
			error = EINVAL;
		else if (cmd == VIDIOC_STREAMOFF)
			stream_off(s, q);
		else {
			q->streaming = true;
			wakeup(&v->requests);
		}
		break;
	case VIDIOC_QUERY_EXT_CTRL:
		error = control_query((struct v4l2_query_ext_ctrl *)data);
		break;
	case VIDIOC_G_EXT_CTRLS:
	case VIDIOC_S_EXT_CTRLS:
	case VIDIOC_TRY_EXT_CTRLS:
		/* (the current values are the decoder's while it works) */
		while (s->running && r == NULL)
			(void)sx_sleep(s, &v->lock, 0, "avdctl", 0);
		error = controls_ioctl(s, cmd,
		    (struct v4l2_ext_controls *)data, r);
		break;
	case FIONBIO:		/* fcntl()'s; the flag comes with each call */
	case FIOASYNC:
		break;
	default:
		error = ENOTTY;
		break;
	}
	sx_xunlock(&v->lock);
	if (fp != NULL)
		fdrop(fp, td);
	return (error);
}

static struct cdevsw video_cdevsw = {
	.d_version =	D_VERSION,
	.d_name =	"avd_video",
	.d_open =	video_open,
	.d_ioctl =	video_ioctl,
	.d_poll =	video_poll,
	.d_mmap_single = video_mmap,
};

/* --- the media device --- */

static int
media_ioctl(struct cdev *cdev, u_long cmd, caddr_t data, int fflag __unused,
    struct thread *td)
{
	struct avd_v4l2 *v = cdev->si_drv1;
	int error;

	switch (cmd) {
	case MEDIA_IOC_DEVICE_INFO: {
		struct media_device_info *i = (struct media_device_info *)data;

		memset(i, 0, sizeof(*i));
		strlcpy(i->driver, "avd", sizeof(i->driver));
		strlcpy(i->model, "avd", sizeof(i->model));
		snprintf(i->bus_info, sizeof(i->bus_info), "platform:%s",
		    device_get_nameunit(v->dev));
		i->media_version = i->driver_version = 6 << 16 | 12 << 8;
		return (0);
	}
	case MEDIA_IOC_G_TOPOLOGY: {
		struct media_v2_topology *t = (struct media_v2_topology *)data;
		struct media_v2_interface i;

		/* only what leads to the video device */
		if (t->ptr_interfaces != 0) {
			if (t->num_interfaces < 1)
				return (ENOSPC);
			memset(&i, 0, sizeof(i));
			i.id = 1;
			i.intf_type = MEDIA_INTF_T_V4L_VIDEO;
			i.devnode.major = major(dev2udev(v->video));
			i.devnode.minor = minor(dev2udev(v->video));
			error = copyout(&i, (void *)(uintptr_t)
			    t->ptr_interfaces, sizeof(i));
			if (error != 0)
				return (error);
		}
		t->topology_version = 1;
		t->num_interfaces = 1;
		t->num_entities = t->num_pads = t->num_links = 0;
		return (0);
	}
	case MEDIA_IOC_REQUEST_ALLOC:
		return (req_alloc(v, td, (int *)data));
	case FIONBIO:
	case FIOASYNC:
		return (0);
	default:
		return (ENOTTY);
	}
}

static struct cdevsw media_cdevsw = {
	.d_version =	D_VERSION,
	.d_name =	"avd_media",
	.d_ioctl =	media_ioctl,
};

/*
 * The decoder's first /dev/videoN.  Programs take video0 for the camera,
 * whose driver (apple_isp) loads after this one at boot.  The tunable
 * hw.apple_avd.video_first changes it: 0 tests the camera's driver with
 * its name taken.
 */
#define	AVD_VIDEO_FIRST		10

/* The first /dev/<name>N that is free, from first on. */
static int
make_numbered(struct avd_v4l2 *v, struct cdevsw *sw, const char *name,
    int first, struct cdev **devp)
{
	struct make_dev_args args;
	int error, n;

	for (n = first; n < 64; n++) {
		make_dev_args_init(&args);
		args.mda_flags = MAKEDEV_CHECKNAME | MAKEDEV_WAITOK;
		args.mda_devsw = sw;
		args.mda_uid = UID_ROOT;
		args.mda_gid = GID_VIDEO;
		args.mda_mode = 0660;
		args.mda_si_drv1 = v;
		error = make_dev_s(&args, devp, "%s%d", name, n);
		if (error != EEXIST)
			return (error);
	}
	return (EEXIST);
}

int
avd_v4l2_attach(device_t dev, void *sc, struct avd_dev *avd,
    struct avd_v4l2 **vp)
{
	struct avd_v4l2 *v;
	int error, first = AVD_VIDEO_FIRST;

	TUNABLE_INT_FETCH("hw.apple_avd.video_first", &first);
	if (first < 0)
		first = 0;
	v = malloc(sizeof(*v), M_APPLEAVD, M_WAITOK | M_ZERO);
	v->dev = dev;
	v->sc = sc;
	v->avd = avd;
	sx_init(&v->lock, "avd_v4l2");
	TAILQ_INIT(&v->requests);
	error = kthread_add(decode_thread, v, NULL, &v->td, 0, 0, "avd");
	if (error == 0)
		error = make_numbered(v, &video_cdevsw, "video", first,
		    &v->video);
	if (error == 0)
		error = make_numbered(v, &media_cdevsw, "media", 0, &v->media);
	if (error != 0) {
		(void)avd_v4l2_detach(v);
		return (error);
	}
	device_printf(dev, "/dev/%s, /dev/%s\n", devtoname(v->video),
	    devtoname(v->media));
	*vp = v;
	return (0);
}

int
avd_v4l2_detach(struct avd_v4l2 *v)
{

	sx_xlock(&v->lock);
	if (v->opens != 0 || v->nrequests != 0) {
		sx_xunlock(&v->lock);
		return (EBUSY);
	}
	v->stop = true;
	wakeup(&v->requests);
	while (v->td != NULL)
		(void)sx_sleep(&v->td, &v->lock, 0, "avdstop", 0);
	sx_xunlock(&v->lock);
	/* (out of this module's code, too) */
	pause("avdstop", MAX(hz / 50, 1));
	if (v->media != NULL)
		destroy_dev(v->media);
	if (v->video != NULL)
		destroy_dev(v->video);
	sx_destroy(&v->lock);
	free(v, M_APPLEAVD);
	return (0);
}
