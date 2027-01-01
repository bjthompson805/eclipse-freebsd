/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * darwin-video-host [-d device] [-u user] [-v]: the video decoder of the Apple
 * root's VideoToolbox, a FreeBSD program.  VideoToolbox there takes itself
 * for a virtual machine's and sends its compressed frames to its "host":
 * darwin.ko passes the messages to /dev/darwin_pvvideo (darwin_pvvideo.h),
 * and this decodes them with FFmpeg on VA-API (the Mac's video decoder,
 * apple_avd), or on the CPU what the hardware refuses in mid-stream, into
 * the IOSurfaces of the program that plays the video.
 *
 * While this doesn't run, VideoToolbox decodes on the CPU.  Processes ask
 * once whether there is a host, so it is started before the Apple root
 * (apple-open does).
 *
 * -u: root opens the device, and the rest runs as user.  -v logs each
 * message (-vv: and its bytes).
 *
 * The protocol, as VideoToolbox (macOS 26) has it; darwin_pvvideo.c has a
 * message's header.  Each request gets a reply of the same type, with the
 * same number.
 *
 *  the guest asks
 *	'decs'	the host's decoders: ,ver 6; reply ,dec ,ver
 *	'dcap'	a codec's profiles and levels: ,ver ,cod; reply ,dca ,ver
 *	'+dec'	a decoder: ,cod codec type, ,ver 6; reply ,err ,ver
 *	'dsta'	start: ,fds format description, ,blu; reply ,err
 *	'dcan'	can it take this format: ,fds; reply ,can
 *	'dfrm'	a frame: ,frm its reference, ,dfl flags, ,sbf the sample;
 *		reply ,err ,inf
 *	'dfin'	finish delayed frames; reply ,err
 *	'dset' 'dcop' 'dsup' 'dmul' 'dsav'	properties; reply ,err
 *	'dinv'	invalidate; reply ,err
 *	'-dec'	the decoder is gone; no reply
 *  the host asks
 *	'Dpba'	the pixel buffers' attributes: ,pba; no reply
 *	'Dbuf'	a pixel buffer for ,frm; reply ,err ,uui, its IOSurface
 *		with the message
 *	'Demt'	the frame ,frm is in the buffer ,uui: ,err ,inf
 */
#include <sys/param.h>
#include <sys/endian.h>
#include <sys/mman.h>
#include <sys/queue.h>

#include <compat/darwin/darwin_pvvideo.h>

#include <libavcodec/avcodec.h>
#include <libavutil/buffer.h>
#include <libavutil/hwcontext.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixdesc.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <pwd.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define	HEADER		48
#define	PARA_HEADER	16
#define	IMAGE_DESCRIPTION 86	/* its fixed part */
#define	FLAG_REQUEST	1	/* the guest's */
#define	FLAG_TO_GUEST	2	/* a request of the host's */
#define	FLAG_REPLY	4	/* the host's */
#define	FLAG_GUEST_REPLY 8
#define	FLAG_MORE	16	/* the message goes on in the next */

/* VideoToolbox's errors */
#define	ERR_PROPERTY	(-12900)	/* kVTPropertyNotSupportedErr */
#define	ERR_MALFUNCTION	(-12911)	/* kVTVideoDecoderMalfunctionErr */
#define	ERR_BAD_DATA	(-12909)	/* kVTVideoDecoderBadDataErr */
#define	ERR_UNSUPPORTED	(-12910)	/* ...UnsupportedDataFormatErr */
#define	ERR_NO_DECODER	(-12906)	/* kVTCouldNotFindVideoDecoderErr */
#define	INFO_DROPPED	2		/* kVTDecodeInfo_FrameDropped */

#define	REPLY_SECS	5		/* a guest answers within this */
#define	QUEUE_MAX	64		/* messages waiting for a session */
#define	MAPS		24		/* a session's mapped surfaces */
#define	DIM_MAX		4096

/* bytes of a message; not a copy */
struct span {
	const uint8_t	*p;
	size_t		n;
};

struct message {
	STAILQ_ENTRY(message) link;
	struct pvv_msg	h;
	uint8_t		data[];
};

struct mapping {
	uint32_t	id;		/* 0: none */
	uint8_t		*p;
	size_t		size;
	uint64_t	used;
};

struct session {
	LIST_ENTRY(session) link;
	uint32_t	conn;
	uint8_t		uuid[PVV_UUID_SIZE];
	pthread_t	thread;
	/* under lock */
	pthread_cond_t	cond;
	STAILQ_HEAD(, message) queue;
	u_int		queued;
	bool		ending;
	uint64_t	waiting;	/* a reply with this number, or 0 */
	struct message	*reply;
	/* the thread's own */
	uint32_t	codec;
	struct message	*part;		/* a frame's parts so far */
	AVCodecContext	*avctx;
	AVFrame		*target;	/* the picture being decoded */
	AVFrame		*out, *map;
	uint32_t	width, height;
	uint32_t	format;		/* the pixel buffers' */
	int		nal_length;
	bool		full_range;
	bool		shown;		/* FFmpeg's order is the samples' */
	struct mapping	maps[MAPS];
	uint64_t	clock;
	uint64_t	frames, software;
	double		busy;
};

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static LIST_HEAD(, session) sessions = LIST_HEAD_INITIALIZER(sessions);
static int dev = -1;
static int verbose;
static uint64_t next_number = 1;	/* under lock */
static AVBufferRef *hw;

static void
say(const char *fmt, ...)
{
	char when[32];
	struct tm tm;
	time_t t = time(NULL);
	va_list ap;

	strftime(when, sizeof(when), "%H:%M:%S", localtime_r(&t, &tm));
	flockfile(stderr);
	fprintf(stderr, "%s darwin-video-host: ", when);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
	funlockfile(stderr);
}

static const char *
fourcc(uint32_t v, char s[5])
{
	int i;

	for (i = 0; i < 4; i++) {
		s[i] = v >> (24 - 8 * i);
		if (s[i] < ' ' || s[i] > '~')
			s[i] = '.';
	}
	s[4] = '\0';
	return (s);
}
#define	FCC(v)	fourcc(v, (char[5]){ 0 })

static double
now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (ts.tv_sec + ts.tv_nsec / 1e9);
}

/* ---- messages in ---- */

/*
 * Boxes (u32 length with its 8 bytes of header, u32 name, the contents):
 * the next one of *s, its name and contents; false at the end, or for a
 * length that doesn't fit.
 */
static bool
box_next(struct span *s, uint32_t *name, struct span *in)
{
	uint32_t n;

	if (s->n < 8)
		return (false);
	n = be32dec(s->p);
	if (n < 8 || n > s->n)
		return (false);
	*name = be32dec(s->p + 4);
	in->p = s->p + 8;
	in->n = n - 8;
	s->p += n;
	s->n -= n;
	return (true);
}

/* The first box called name in s. */
static bool
box_find(struct span s, uint32_t name, struct span *in)
{
	uint32_t k;

	while (box_next(&s, &k, in))
		if (k == name)
			return (true);
	return (false);
}

/* A message's parameter: its value. */
static bool
param(const struct message *m, uint32_t name, struct span *v)
{
	struct span s = { m->data + HEADER, m->h.length - HEADER };
	struct span in;
	uint32_t k;

	while (box_next(&s, &k, &in)) {
		if (k == 'para' && in.n >= 8 && be32dec(in.p) == name) {
			v->p = in.p + 8;
			v->n = in.n - 8;
			return (true);
		}
	}
	return (false);
}

static bool
param_u32(const struct message *m, uint32_t name, uint32_t *v)
{
	struct span s;

	if (!param(m, name, &s) || s.n < 4)
		return (false);
	*v = be32dec(s.p);
	return (true);
}

static uint32_t
msg_type(const struct message *m)
{

	return (be32dec(m->data + 8));
}

static uint32_t
msg_flags(const struct message *m)
{

	return (be32dec(m->data + 12));
}

static uint64_t
msg_number(const struct message *m)
{

	return (be64dec(m->data + 32));
}

static void
dump(const struct message *m, const char *what)
{
	struct span s = { m->data + HEADER, m->h.length - HEADER }, in;
	uint32_t k;
	size_t i;

	say("%s '%s' conn %u pid %u: %u bytes, flags %#x, number %ju, "
	    "%u surfaces (%u)", what, FCC(msg_type(m)), m->h.conn, m->h.pid,
	    m->h.length, msg_flags(m), (uintmax_t)msg_number(m),
	    m->h.nsurfaces, m->h.surfaces[0]);
	while (box_next(&s, &k, &in)) {
		if (k != 'para' || in.n < 8) {
			say("  box '%s' %zu bytes", FCC(k), in.n);
			continue;
		}
		say("  '%s' '%s' %zu bytes", FCC(be32dec(in.p)),
		    FCC(be32dec(in.p + 4)), in.n - 8);
		if (verbose < 2)
			continue;
		flockfile(stderr);
		for (i = 8; i < MIN(in.n, 1536); i++)
			fprintf(stderr, "%02x%s", in.p[i],
			    (i - 8) % 32 == 31 ? "\n" : " ");
		fputc('\n', stderr);
		funlockfile(stderr);
	}
	if (s.n != 0)
		say("  %zu bytes that aren't a box", s.n);
}

/* ---- messages out ---- */

struct out {
	struct pvv_msg	h;
	uint8_t		data[PVV_RECEIVE_MAX];
};

static void
out_start(struct out *o, const struct session *ss, uint32_t type,
    uint32_t flags, uint64_t number)
{

	memset(&o->h, 0, sizeof(o->h));
	o->h.kind = PVV_MESSAGE;
	o->h.conn = ss->conn;
	o->h.length = HEADER;
	memset(o->data, 0, HEADER);
	/* the header is a box of its own: the parameters follow it */
	be32enc(o->data, HEADER);
	be32enc(o->data + 4, 'vtpv');
	be32enc(o->data + 8, type);
	be32enc(o->data + 12, flags);
	memcpy(o->data + 16, ss->uuid, PVV_UUID_SIZE);
	be64enc(o->data + 32, number);
}

static void
out_param(struct out *o, uint32_t name, uint32_t kind, const void *v,
    size_t n)
{
	uint8_t *p = o->data + o->h.length;

	if (n > sizeof(o->data) - o->h.length - PARA_HEADER)
		errx(1, "a message of more than %zu bytes", sizeof(o->data));
	be32enc(p, PARA_HEADER + n);
	be32enc(p + 4, 'para');
	be32enc(p + 8, name);
	be32enc(p + 12, kind);
	memcpy(p + PARA_HEADER, v, n);
	o->h.length += PARA_HEADER + n;
}

static void
out_32(struct out *o, uint32_t name, uint32_t kind, uint32_t v)
{
	uint8_t b[4];

	be32enc(b, v);
	out_param(o, name, kind, b, sizeof(b));
}

static bool
out_send(struct out *o)
{
	size_t n = sizeof(o->h) + o->h.length;
	int i;

	/* its queue is full: it has a second to read some of it */
	for (i = 0; i < 1000; i++) {
		if (write(dev, o, n) == (ssize_t)n)
			return (true);
		if (errno != EAGAIN)
			break;
		usleep(1000);
	}
	if (errno != ENXIO)	/* gone: its close comes next */
		say("a message to connection %u: %s", o->h.conn,
		    strerror(errno));
	return (false);
}

/* The reply to m with an error, and info's flags if there is one. */
static void
reply(struct session *ss, const struct message *m, int32_t error)
{
	struct out o;

	if ((msg_flags(m) & FLAG_REQUEST) == 0)
		return;
	out_start(&o, ss, msg_type(m), FLAG_REPLY, msg_number(m));
	out_32(&o, ',err', '=s32', error);
	if (msg_type(m) == '+dec')
		out_32(&o, ',ver', '=u32', 6);
	if (msg_type(m) == 'dfrm')
		out_32(&o, ',inf', '=u32', 0);
	(void)out_send(&o);
}

/* Send a request to the guest; its reply (the caller's), or NULL. */
static struct message *
ask(struct session *ss, struct out *o)
{
	struct message *m;
	struct timespec ts;
	uint64_t number;

	pthread_mutex_lock(&lock);
	number = next_number++;
	ss->waiting = number;
	ss->reply = NULL;
	pthread_mutex_unlock(&lock);
	be64enc(o->data + 32, number);
	if (!out_send(o)) {
		pthread_mutex_lock(&lock);
		ss->waiting = 0;
		pthread_mutex_unlock(&lock);
		return (NULL);
	}
	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_sec += REPLY_SECS;
	pthread_mutex_lock(&lock);
	while (ss->reply == NULL && !ss->ending)
		if (pthread_cond_timedwait(&ss->cond, &lock, &ts) != 0)
			break;
	m = ss->reply;
	ss->reply = NULL;
	ss->waiting = 0;
	pthread_mutex_unlock(&lock);
	if (m == NULL && !ss->ending)
		say("no reply to '%s'", FCC(be32dec(o->data + 8)));
	return (m);
}

static int32_t
reply_error(const struct message *m)
{
	uint32_t e;

	if (m == NULL)
		return (ERR_MALFUNCTION);
	return (param_u32(m, ',err', &e) ? (int32_t)e : ERR_MALFUNCTION);
}

/* ---- the surfaces ---- */

static void
unmap(struct mapping *mp)
{

	if (mp->id != 0)
		munmap(mp->p, mp->size);
	memset(mp, 0, sizeof(*mp));
}

/* The session's mapping of surface id (size bytes), kept for the next. */
static uint8_t *
surface(struct session *ss, uint32_t id, uint64_t size)
{
	struct mapping *mp, *old = &ss->maps[0];
	void *p;
	int i;

	for (i = 0; i < MAPS; i++) {
		mp = &ss->maps[i];
		if (mp->id == id && mp->size == size) {
			mp->used = ++ss->clock;
			return (mp->p);
		}
		if (mp->used < old->used)
			old = mp;
	}
	p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, dev,
	    PVV_SURFACE_OFFSET(id));
	if (p == MAP_FAILED) {
		say("surface %u: %s", id, strerror(errno));
		return (NULL);
	}
	unmap(old);
	old->id = id;
	old->p = p;
	old->size = size;
	old->used = ++ss->clock;
	return (p);
}

/*
 * The picture f (in the CPU's memory; NV12, P010, or FFmpeg's planar
 * 4:2:0) into surface id.
 */
static int32_t
picture_copy(struct session *ss, const AVFrame *f, uint32_t id)
{
	struct pvv_surface ps[2];
	const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(f->format);
	const uint8_t *s, *s2;
	uint8_t *base, *t;
	uint32_t w, h, x, y;
	size_t bytes;
	int i, wide;

	if (d == NULL || d->log2_chroma_w != 1 || d->log2_chroma_h != 1)
		return (ERR_UNSUPPORTED);
	wide = d->comp[0].depth > 8 ? 2 : 1;
	if (wide != (ss->format == 'x420' || ss->format == 'xf20' ? 2 : 1))
		return (ERR_UNSUPPORTED);
	for (i = 0; i < 2; i++) {
		memset(&ps[i], 0, sizeof(ps[i]));
		ps[i].id = id;
		ps[i].plane = i;
		if (ioctl(dev, PVV_IOC_SURFACE, &ps[i]) != 0) {
			say("surface %u plane %d: %s", id, i,
			    strerror(errno));
			return (ERR_MALFUNCTION);
		}
	}
	w = MIN((uint32_t)f->width, ss->width);
	h = MIN((uint32_t)f->height, ss->height);
	for (i = 0; i < 2; i++) {
		y = i == 0 ? h : howmany(h, 2);
		bytes = (i == 0 ? w : roundup2(w, 2)) * wide;
		if (ps[i].stride < bytes || ps[i].height < y ||
		    ps[i].offset > ps[i].size ||
		    ps[i].stride * y > ps[i].size - ps[i].offset) {
			say("surface %u plane %d: %jux%ju stride %ju is too "
			    "small for %ux%u", id, i, (uintmax_t)ps[i].width,
			    (uintmax_t)ps[i].height, (uintmax_t)ps[i].stride,
			    w, h);
			return (ERR_MALFUNCTION);
		}
	}
	if ((base = surface(ss, id, ps[0].size)) == NULL)
		return (ERR_MALFUNCTION);

	t = base + ps[0].offset;
	for (y = 0; y < h; y++, t += ps[0].stride) {
		s = f->data[0] + (ptrdiff_t)y * f->linesize[0];
		if (wide == 2 && d->comp[0].shift == 0)
			/* the value in the low bits; a surface's is high */
			for (x = 0; x < w; x++)
				((uint16_t *)t)[x] =
				    ((const uint16_t *)s)[x] <<
				    (16 - d->comp[0].depth);
		else
			memcpy(t, s, (size_t)w * wide);
	}
	w = howmany(w, 2);
	h = howmany(h, 2);
	t = base + ps[1].offset;
	for (y = 0; y < h; y++, t += ps[1].stride) {
		s = f->data[1] + (ptrdiff_t)y * f->linesize[1];
		if (d->comp[1].plane == d->comp[2].plane) {
			memcpy(t, s, (size_t)w * 2 * wide);
			continue;
		}
		s2 = f->data[2] + (ptrdiff_t)y * f->linesize[2];
		if (wide == 1) {
			for (x = 0; x < w; x++) {
				t[2 * x] = s[x];
				t[2 * x + 1] = s2[x];
			}
			continue;
		}
		for (x = 0; x < w; x++) {
			((uint16_t *)t)[2 * x] = ((const uint16_t *)s)[x] <<
			    (16 - d->comp[1].depth);
			((uint16_t *)t)[2 * x + 1] =
			    ((const uint16_t *)s2)[x] <<
			    (16 - d->comp[2].depth);
		}
	}
	return (0);
}

/* ---- the decoder ---- */

static enum AVCodecID
codec_id(uint32_t type)
{

	switch (type) {
	case 'avc1':
	case 'avc3':
		return (AV_CODEC_ID_H264);
	case 'hvc1':
	case 'hev1':
		return (AV_CODEC_ID_HEVC);
	case 'vp09':
		return (AV_CODEC_ID_VP9);
	case 'av01':
		return (AV_CODEC_ID_AV1);
	}
	return (AV_CODEC_ID_NONE);
}

/* The box name anywhere in s. */
static bool
box_search(struct span s, uint32_t name, int depth, struct span *v)
{
	struct span in;
	uint32_t type;

	if (depth > 12)
		return (false);
	while (box_next(&s, &type, &in)) {
		if (type == name) {
			*v = in;
			return (true);
		}
		if (box_search(in, name, depth + 1, v))
			return (true);
	}
	return (false);
}

struct config {
	uint32_t	codec;
	struct span	data;		/* avcC, hvcC, vpcC, av1C */
	uint32_t	width, height;
	int		nal_length;
	int		depth;
	bool		full_range;
	bool		software;	/* not for the hardware */
};

/*
 * Whether an AV1 stream may have film grain, noise that a decoder adds to
 * each picture it shows: the hardware doesn't, dav1d does.  It is the last
 * bit of the sequence header (film_grain_params_present), before the
 * trailing one bit and its zeros.  obus: the 'av1C' box's.
 */
static bool
av1_film_grain(struct span obus)
{
	size_t n, size;
	uint8_t head;
	int bit, shift;

	while (obus.n > 0) {
		head = obus.p[0];
		n = (head & 4) != 0 ? 2 : 1;	/* an extension */
		if (n > obus.n)
			return (false);
		size = obus.n - n;
		if ((head & 2) != 0) {		/* a size, LEB128 */
			for (size = 0, shift = 0; ; shift += 7) {
				if (n >= obus.n || shift > 28)
					return (false);
				size |= (size_t)(obus.p[n] & 0x7f) << shift;
				if ((obus.p[n++] & 0x80) == 0)
					break;
			}
		}
		if (size > obus.n - n)
			return (false);
		obus.p += n;
		obus.n -= n;
		if ((head >> 3 & 15) == 1) {	/* the sequence header */
			while (size > 0 && obus.p[size - 1] == 0)
				size--;
			if (size == 0)
				return (false);
			bit = ffs(obus.p[size - 1]);	/* 1: the lowest */
			if (bit < 8)
				return ((obus.p[size - 1] >> bit & 1) != 0);
			return (size > 1 && (obus.p[size - 2] & 1) != 0);
		}
		obus.p += size;
		obus.n -= size;
	}
	return (false);
}

/*
 * A format this decodes, or VideoToolbox's error.  fds is a QuickTime image
 * description, as in a movie's 'stsd':
 *
 *	0	u32	size
 *	4	u32	the codec
 *	32	u16	width
 *	34	u16	height
 *	86		boxes: 'hvcC', 'avcC', 'vpcC', 'av1C', 'colr', ...
 */
static int32_t
config_read(struct span fds, struct config *cf)
{
	struct span boxes, v;

	memset(cf, 0, sizeof(*cf));
	if (fds.n < IMAGE_DESCRIPTION)
		return (ERR_UNSUPPORTED);
	cf->codec = be32dec(fds.p + 4);
	cf->width = be16dec(fds.p + 32);
	cf->height = be16dec(fds.p + 34);
	boxes.p = fds.p + IMAGE_DESCRIPTION;
	boxes.n = fds.n - IMAGE_DESCRIPTION;
	if (cf->width == 0 || cf->height == 0 || cf->width > DIM_MAX ||
	    cf->height > DIM_MAX)
		return (ERR_UNSUPPORTED);
	/* 'nclx': three u16 (primaries, transfer, matrix), then the range */
	cf->full_range = box_find(boxes, 'colr', &v) && v.n >= 11 &&
	    be32dec(v.p) == 'nclx' && (v.p[10] & 0x80) != 0;
	switch (codec_id(cf->codec)) {
	case AV_CODEC_ID_H264:
		if (!box_find(boxes, 'avcC', &cf->data) ||
		    cf->data.n < 7)
			return (ERR_UNSUPPORTED);
		cf->nal_length = (cf->data.p[4] & 3) + 1;
		cf->depth = 8;
		switch (cf->data.p[1]) {	/* the profile */
		case 66:
		case 77:
		case 100:
			return (0);
		}
		return (ERR_UNSUPPORTED);
	case AV_CODEC_ID_HEVC:
		if (!box_find(boxes, 'hvcC', &cf->data) ||
		    cf->data.n < 23)
			return (ERR_UNSUPPORTED);
		cf->nal_length = (cf->data.p[21] & 3) + 1;
		cf->depth = (cf->data.p[17] & 7) + 8;
		if ((cf->data.p[1] & 0x1f) != 1 &&
		    (cf->data.p[1] & 0x1f) != 2)	/* Main, Main 10 */
			return (ERR_UNSUPPORTED);
		if ((cf->data.p[16] & 3) != 1 ||	/* 4:2:0 */
		    (cf->depth != 8 && cf->depth != 10))
			return (ERR_UNSUPPORTED);
		return (0);
	case AV_CODEC_ID_VP9:
		/* version and flags, profile, level, depth and the rest */
		if (!box_find(boxes, 'vpcC', &cf->data) ||
		    cf->data.n < 7)
			return (ERR_UNSUPPORTED);
		cf->depth = cf->data.p[6] >> 4;
		cf->full_range |= (cf->data.p[6] & 1) != 0;
		if (cf->data.p[4] != (cf->depth == 10 ? 2 : 0) ||
		    (cf->depth != 8 && cf->depth != 10) ||
		    (cf->data.p[6] >> 1 & 7) > 1)	/* 4:2:0 */
			return (ERR_UNSUPPORTED);
		return (0);
	case AV_CODEC_ID_AV1:
		if (!box_find(boxes, 'av1C', &cf->data) ||
		    cf->data.n < 4)
			return (ERR_UNSUPPORTED);
		cf->depth = (cf->data.p[2] & 0x40) != 0 ? 10 : 8;
		if (cf->data.p[1] >> 5 != 0 ||		/* Main */
		    (cf->data.p[2] & 0x3c) != 0x0c)	/* 4:2:0, 10 bits */
			return (ERR_UNSUPPORTED);
		v.p = cf->data.p + 4;
		v.n = cf->data.n - 4;
		cf->software = av1_film_grain(v);
		return (0);
	default:
		return (ERR_UNSUPPORTED);
	}
}

static enum AVPixelFormat
get_format(AVCodecContext *c, const enum AVPixelFormat *list)
{
	const enum AVPixelFormat *p;
	const AVPixFmtDescriptor *d;

	for (p = list; *p != AV_PIX_FMT_NONE; p++)
		if (*p == AV_PIX_FMT_VAAPI)
			return (*p);
	for (p = list; *p != AV_PIX_FMT_NONE; p++) {
		d = av_pix_fmt_desc_get(*p);
		if (d != NULL && (d->flags & AV_PIX_FMT_FLAG_HWACCEL) == 0) {
			say("%s %dx%d: on the CPU", c->codec->name, c->width,
			    c->height);
			return (*p);
		}
	}
	return (AV_PIX_FMT_NONE);
}

/*
 * FFmpeg gives pictures in the order they are shown, later than they are
 * decoded; VideoToolbox wants each as soon as it is.  The decoder asks for
 * a buffer when it starts a picture, and has given the hardware all of it
 * when it returns: so this remembers the buffer.
 *
 * VP9 and AV1 have no such order: a sample has one picture to show, besides
 * hidden ones, or says to show an earlier one, and FFmpeg gives it at once.
 */
static int
get_buffer(AVCodecContext *c, AVFrame *f, int flags)
{
	struct session *ss = c->opaque;
	int error;

	error = avcodec_default_get_buffer2(c, f, flags);
	if (error == 0) {
		av_frame_unref(ss->target);
		error = av_frame_ref(ss->target, f);
	}
	return (error);
}

static void
decoder_close(struct session *ss)
{
	int i;

	if (ss->frames != 0)
		say("session of connection %u: %ju frames (%ju on the CPU), "
		    "%.1f ms each", ss->conn, (uintmax_t)ss->frames,
		    (uintmax_t)ss->software, ss->busy * 1e3 / ss->frames);
	ss->frames = ss->software = 0;
	ss->busy = 0;
	avcodec_free_context(&ss->avctx);
	av_frame_free(&ss->target);
	av_frame_free(&ss->out);
	av_frame_free(&ss->map);
	for (i = 0; i < MAPS; i++)
		unmap(&ss->maps[i]);
}

static int32_t
decoder_open(struct session *ss, const struct config *cf)
{
	enum AVCodecID id = codec_id(cf->codec);
	const AVCodec *codec;
	AVCodecContext *c;

	decoder_close(ss);
	/* (of AV1's decoders only "av1" is for hardware, and for nothing else) */
	if (id == AV_CODEC_ID_AV1)
		codec = avcodec_find_decoder_by_name(cf->software ?
		    "libdav1d" : "av1");
	else
		codec = avcodec_find_decoder(id);
	if (codec == NULL || (c = avcodec_alloc_context3(codec)) == NULL)
		return (ERR_NO_DECODER);
	ss->avctx = c;
	ss->target = av_frame_alloc();
	ss->out = av_frame_alloc();
	ss->map = av_frame_alloc();
	c->extradata = av_mallocz(cf->data.n + AV_INPUT_BUFFER_PADDING_SIZE);
	if (ss->target == NULL || ss->out == NULL || ss->map == NULL ||
	    c->extradata == NULL)
		return (ERR_MALFUNCTION);
	memcpy(c->extradata, cf->data.p, cf->data.n);
	c->extradata_size = cf->data.n;
	c->opaque = ss;
	ss->shown = id == AV_CODEC_ID_VP9 || id == AV_CODEC_ID_AV1;
	if (!ss->shown)
		c->get_buffer2 = get_buffer;
	/* a picture in, a picture out: no threads that hold some back */
	if (cf->software) {
		c->flags |= AV_CODEC_FLAG_LOW_DELAY;
		c->thread_count = 0;	/* within a picture */
	} else {
		c->get_format = get_format;
		c->hw_device_ctx = av_buffer_ref(hw);
		c->thread_count = 1;
	}
	/* those shown last, held for reordering, and the guest's */
	c->extra_hw_frames = 4;
	if (avcodec_open2(c, codec, NULL) < 0)
		return (ERR_UNSUPPORTED);
	ss->width = cf->width;
	ss->height = cf->height;
	ss->nal_length = cf->nal_length;
	return (0);
}

/* Decode a sample; its picture is in ss->target, if it has one. */
static int32_t
decode(struct session *ss, struct span s)
{
	AVPacket *pkt;
	int error;

	av_frame_unref(ss->target);
	if ((pkt = av_packet_alloc()) == NULL ||
	    av_new_packet(pkt, s.n) != 0) {
		av_packet_free(&pkt);
		return (ERR_MALFUNCTION);
	}
	memcpy(pkt->data, s.p, s.n);
	error = avcodec_send_packet(ss->avctx, pkt);
	av_packet_free(&pkt);
	while (error == 0) {
		error = avcodec_receive_frame(ss->avctx, ss->out);
		if (error == 0 && ss->shown) {
			av_frame_unref(ss->target);
			av_frame_move_ref(ss->target, ss->out);
		} else if (error == 0)
			av_frame_unref(ss->out);
	}
	if (error == AVERROR(EAGAIN))
		return (0);
	say("decoding: %s", av_err2str(error));
	return (ERR_BAD_DATA);
}

/* ---- the requests ---- */

#define	PLIST_START							\
	"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"			\
	"<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "	\
	"\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"		\
	"<plist version=\"1.0\">"
#define	PLIST_END	"</plist>\n"

/* 'decs': the host's decoders, which VideoToolbox adds to its own. */
static void
decoders_send(struct session *ss, const struct message *m)
{
	static const struct {
		uint32_t	codec;
		const char	*name;
	} list[] = {
		{ 'avc1', "H.264" },
		{ 'hvc1', "HEVC" },
		{ 'vp09', "VP9" },
		{ 'av01', "AV1" },
	};
	struct out o;
	char xml[4096];
	size_t i, n;

	n = snprintf(xml, sizeof(xml), PLIST_START "<array>");
	for (i = 0; i < nitems(list); i++)
		n += snprintf(xml + n, sizeof(xml) - n, "<dict>"
		    "<key>CMClassImplementationID</key>"
		    "<string>org.eclipse-freebsd.videodecoder.%s</string>"
		    "<key>CMClassImplementationName</key>"
		    "<string>Eclipse FreeBSD %s</string>"
		    "<key>VTCodecType</key><string>%s</string>"
		    "<key>VTRating</key><integer>1000</integer>"
		    "</dict>", FCC(list[i].codec), list[i].name,
		    FCC(list[i].codec));
	n += snprintf(xml + n, sizeof(xml) - n, "</array>" PLIST_END);
	out_start(&o, ss, 'decs', FLAG_REPLY, msg_number(m));
	out_param(&o, ',dec', '=pls', xml, n);
	out_32(&o, ',ver', '=u32', 6);
	(void)out_send(&o);
}

/*
 * 'dcap': what a codec's decoder can do, in place of what VideoToolbox says
 * of its own; QuickTime Player goes by it.  It asks for HEVC and Dolby
 * Vision.  Profiles 3 and 4 are for its decoder on the CPU, which still has
 * them.  Levels are HEVC's, times 30: 5.1 is 4K at 60 Hz.
 *
 * VP9's and AV1's have more in a profile, and other numbers for the same
 * level: 51, and AV1's seq_level_idx 13.  Chroma formats are AV1's bits for
 * 4:2:0, with either place of the samples.
 */
static void
capabilities_send(struct session *ss, const struct message *m)
{
	static const char hevc[] = PLIST_START "<dict>"
	    "<key>VTIsHDRAllowedOnDevice</key><true/>"
	    "<key>VTSupportedProfiles</key><array><integer>1</integer>"
	    "<integer>2</integer><integer>3</integer><integer>4</integer>"
	    "</array><key>VTPerProfileSupport</key><dict>"
#define	PROFILE(n)	"<key>" n "</key><dict>"			\
	    "<key>VTIsHardwareAccelerated</key><true/>"			\
	    "<key>VTMaxDecodeLevel</key><integer>153</integer>"		\
	    "<key>VTMaxPlaybackLevel</key><integer>153</integer></dict>"
	    PROFILE("1") PROFILE("2")
#undef PROFILE
	    "<key>3</key><dict/><key>4</key><dict/>"
	    "</dict></dict>" PLIST_END;
#define	PROFILE(n, level, depths)					\
	    "<key>" n "</key><dict>"					\
	    "<key>VTIsHardwareAccelerated</key><true/>"			\
	    "<key>VTMaxDecodeLevel</key><integer>" level "</integer>"	\
	    "<key>VTMaxPlaybackLevel</key><integer>" level "</integer>"	\
	    "<key>VTMaxHDRPlaybackLevel</key><integer>" level "</integer>" \
	    "<key>VTChromaSubsampling</key><array><string>110</string>"	\
	    "<string>111</string></array>"				\
	    "<key>VTColorDepth</key><array>" depths "</array></dict>"
#define	EIGHT	"<string>08</string>"
#define	TEN	"<string>10</string>"
	static const char vp9[] = PLIST_START "<dict>"
	    "<key>VTIsHDRAllowedOnDevice</key><true/>"
	    "<key>VTSupportedProfiles</key><array><integer>0</integer>"
	    "<integer>2</integer></array><key>VTPerProfileSupport</key><dict>"
	    PROFILE("0", "51", EIGHT) PROFILE("2", "51", TEN)
	    "</dict></dict>" PLIST_END;
	static const char av1[] = PLIST_START "<dict>"
	    "<key>VTIsHDRAllowedOnDevice</key><true/>"
	    "<key>VTSupportedProfiles</key><array><integer>0</integer>"
	    "</array><key>VTPerProfileSupport</key><dict>"
	    PROFILE("0", "13", EIGHT TEN)
	    "</dict></dict>" PLIST_END;
#undef PROFILE
#undef EIGHT
#undef TEN
	struct out o;
	uint32_t codec;

	out_start(&o, ss, 'dcap', FLAG_REPLY, msg_number(m));
	if (!param_u32(m, ',cod', &codec))
		codec = 0;
	switch (codec_id(codec)) {
	case AV_CODEC_ID_HEVC:
		out_param(&o, ',dca', '=pls', hevc, sizeof(hevc) - 1);
		break;
	case AV_CODEC_ID_VP9:
		out_param(&o, ',dca', '=pls', vp9, sizeof(vp9) - 1);
		break;
	case AV_CODEC_ID_AV1:
		out_param(&o, ',dca', '=pls', av1, sizeof(av1) - 1);
		break;
	default:
		break;
	}
	out_32(&o, ',ver', '=u32', 6);
	(void)out_send(&o);
}

/* The pixel buffers this makes, for VideoToolbox's pool. */
static void
attributes_send(struct session *ss)
{
	struct out o;
	char xml[1024];
	int n;

	n = snprintf(xml, sizeof(xml),
	    PLIST_START "<dict>"
	    "<key>PixelFormatType</key><integer>%u</integer>"
	    "<key>Width</key><integer>%u</integer>"
	    "<key>Height</key><integer>%u</integer>"
	    "<key>IOSurfaceProperties</key><dict/>"
	    "</dict>" PLIST_END, ss->format, ss->width, ss->height);
	out_start(&o, ss, 'Dpba', 0, 0);	/* it has no reply */
	out_param(&o, ',pba', '=pls', xml, n);
	(void)out_send(&o);
}

static int32_t
session_start(struct session *ss, const struct message *m)
{
	struct config cf;
	struct span fds;
	int32_t error;

	if (!param(m, ',fds', &fds))
		return (ERR_UNSUPPORTED);
	error = config_read(fds, &cf);
	if (error == 0)
		error = decoder_open(ss, &cf);
	if (error == 0) {
		ss->full_range = cf.full_range ||
		    ss->avctx->color_range == AVCOL_RANGE_JPEG;
		ss->format = cf.depth > 8 ?
		    (ss->full_range ? 'xf20' : 'x420') :
		    (ss->full_range ? '420f' : '420v');
		attributes_send(ss);
	}
	say("connection %u (pid %u): '%s' %ux%u, %d bits: %s (%d)", ss->conn,
	    m->h.pid, FCC(cf.codec), cf.width, cf.height, cf.depth,
	    error == 0 ? "decoding" : "refused", error);
	return (error);
}

/*
 * The decoded picture into a pixel buffer of the guest's: its UUID, or an
 * error.
 */
static int32_t
picture_give(struct session *ss, struct span ref, uint8_t uuid[PVV_UUID_SIZE])
{
	AVFrame *f = ss->target;
	struct message *r;
	struct out o;
	struct span u;
	int32_t error;

	out_start(&o, ss, 'Dbuf', FLAG_TO_GUEST, 0);
	out_param(&o, ',frm', '=s64', ref.p, ref.n);
	r = ask(ss, &o);
	error = reply_error(r);
	if (error == 0 && (r->h.surfaces[0] == 0 || !param(r, ',uui', &u) ||
	    u.n < PVV_UUID_SIZE))
		error = ERR_MALFUNCTION;
	if (error != 0) {
		say("no pixel buffer: %d", error);
		free(r);
		return (error);
	}
	memcpy(uuid, u.p, PVV_UUID_SIZE);

	if (f->format == AV_PIX_FMT_VAAPI) {
		/* the surface's own memory if it can be had, or a copy */
		av_frame_unref(ss->map);
		if (av_hwframe_map(ss->map, f, AV_HWFRAME_MAP_READ) < 0) {
			av_frame_unref(ss->map);
			if (av_hwframe_transfer_data(ss->map, f, 0) < 0)
				error = ERR_BAD_DATA;
		}
		if (error == 0)
			error = picture_copy(ss, ss->map, r->h.surfaces[0]);
		av_frame_unref(ss->map);
	} else {
		ss->software++;
		error = picture_copy(ss, f, r->h.surfaces[0]);
	}
	free(r);
	return (error);
}

/* A whole frame's message. */
static void
session_frame(struct session *ss, const struct message *m)
{
	uint8_t uuid[PVV_UUID_SIZE];
	struct span ref, sbf, data;
	struct out o;
	uint32_t info = 0;
	int32_t error;
	bool have = false;
	double t = now();

	if (!param(m, ',frm', &ref) || ref.n != 8 ||
	    !param(m, ',sbf', &sbf)) {
		reply(ss, m, ERR_BAD_DATA);
		return;
	}
	if (ss->avctx == NULL)
		error = ERR_MALFUNCTION;
	else if (!box_search(sbf, 'sdat', 0, &data))
		error = ERR_BAD_DATA;
	else
		error = decode(ss, data);
	if (error == 0 && ss->target->buf[0] == NULL)
		info = INFO_DROPPED;	/* nothing to show in it */
	else if (error == 0) {
		error = picture_give(ss, ref, uuid);
		have = error == 0;
	}
	ss->frames++;
	ss->busy += now() - t;

	/* before the reply: a frame asked for synchronously is there then */
	out_start(&o, ss, 'Demt', FLAG_TO_GUEST, 0);
	out_param(&o, ',frm', '=s64', ref.p, ref.n);
	out_32(&o, ',err', '=s32', error);
	out_32(&o, ',inf', '=u32', info);
	if (have)
		out_param(&o, ',uui', '=uui', uuid, sizeof(uuid));
	free(ask(ss, &o));
	reply(ss, m, 0);
}

/*
 * 'dfrm': a sample of more than 2 MB comes in parts, messages of the same
 * type of which only the last has no FLAG_MORE; the later ones have more of
 * ,sbf.  Joined into one message.
 */
static void
session_frame_part(struct session *ss, struct message *m)
{
	struct message *j, *p = ss->part;
	struct span old, add;
	size_t head, n;

	if (p != NULL) {
		ss->part = NULL;
		if (!param(p, ',sbf', &old) || !param(m, ',sbf', &add) ||
		    old.n + add.n > PVV_SEND_MAX) {
			say("a frame's part has no sample");
			reply(ss, m, ERR_BAD_DATA);
			free(p);
			return;
		}
		/* up to the end of ,sbf, which is the last parameter */
		head = old.p - p->data;
		n = head + old.n + add.n;
		if ((j = malloc(sizeof(*j) + n)) == NULL)
			err(1, NULL);
		j->h = m->h;
		j->h.length = n;
		memcpy(j->data, p->data, head + old.n);
		memcpy(j->data + head + old.n, add.p, add.n);
		memcpy(j->data, m->data, HEADER);	/* flags, number */
		be32enc(j->data + head - PARA_HEADER,
		    PARA_HEADER + old.n + add.n);
		free(p);
		if (msg_flags(m) & FLAG_MORE)
			ss->part = j;
		else {
			session_frame(ss, j);
			free(j);
		}
		return;
	}
	if (msg_flags(m) & FLAG_MORE) {
		if ((ss->part = malloc(sizeof(*m) + m->h.length)) == NULL)
			err(1, NULL);
		memcpy(ss->part, m, sizeof(*m) + m->h.length);
		return;
	}
	session_frame(ss, m);
}

static void
session_message(struct session *ss, struct message *m)
{
	struct config cf;
	struct out o;
	struct span fds;
	bool can;

	switch (msg_type(m)) {
	case 'decs':
		decoders_send(ss, m);
		return;
	case 'dcap':
		capabilities_send(ss, m);
		return;
	case '+dec':
		if (!param_u32(m, ',cod', &ss->codec) ||
		    codec_id(ss->codec) == AV_CODEC_ID_NONE)
			reply(ss, m, ERR_NO_DECODER);
		else
			reply(ss, m, 0);
		return;
	case 'dsta':
		reply(ss, m, session_start(ss, m));
		return;
	case 'dcan':
		can = param(m, ',fds', &fds) && config_read(fds, &cf) == 0 &&
		    ss->avctx != NULL && cf.width == ss->width &&
		    cf.height == ss->height &&
		    cf.data.n == (size_t)ss->avctx->extradata_size &&
		    memcmp(cf.data.p, ss->avctx->extradata, cf.data.n) == 0;
		out_start(&o, ss, 'dcan', FLAG_REPLY, msg_number(m));
		out_32(&o, ',can', '=s32', can);
		(void)out_send(&o);
		return;
	case 'dfrm':
		session_frame_part(ss, m);
		return;
	case 'dfin':		/* each frame is out before the next */
		reply(ss, m, 0);
		return;
	case 'dinv':
		decoder_close(ss);
		reply(ss, m, 0);
		return;
	case 'dset':
	case 'dmul':
	case 'dcop':
	case 'dsup':
	case 'dsav':
		reply(ss, m, ERR_PROPERTY);
		return;
	case '-dec':
		return;
	}
	say("message '%s' isn't known", FCC(msg_type(m)));
	reply(ss, m, ERR_UNSUPPORTED);
}

static void *
session_run(void *arg)
{
	struct session *ss = arg;
	struct message *m;

	pthread_mutex_lock(&lock);
	for (;;) {
		while ((m = STAILQ_FIRST(&ss->queue)) == NULL && !ss->ending)
			pthread_cond_wait(&ss->cond, &lock);
		if (ss->ending)
			break;
		STAILQ_REMOVE_HEAD(&ss->queue, link);
		ss->queued--;
		pthread_mutex_unlock(&lock);
		session_message(ss, m);
		free(m);
		pthread_mutex_lock(&lock);
	}
	while ((m = STAILQ_FIRST(&ss->queue)) != NULL) {
		STAILQ_REMOVE_HEAD(&ss->queue, link);
		free(m);
	}
	free(ss->reply);
	pthread_mutex_unlock(&lock);
	/* out of the list since it began to end */
	decoder_close(ss);
	free(ss->part);
	pthread_cond_destroy(&ss->cond);
	free(ss);
	return (NULL);
}

/* ---- the device ---- */

static struct session *
session_find(uint32_t conn, const uint8_t *uuid)
{
	struct session *ss;

	LIST_FOREACH(ss, &sessions, link)
		if (ss->conn == conn &&
		    memcmp(ss->uuid, uuid, PVV_UUID_SIZE) == 0)
			return (ss);
	return (NULL);
}

static void
session_new(uint32_t conn, const uint8_t *uuid)
{
	struct session *ss;
	int error;

	if ((ss = calloc(1, sizeof(*ss))) == NULL)
		err(1, NULL);
	ss->conn = conn;
	memcpy(ss->uuid, uuid, PVV_UUID_SIZE);
	pthread_cond_init(&ss->cond, NULL);
	STAILQ_INIT(&ss->queue);
	LIST_INSERT_HEAD(&sessions, ss, link);
	error = pthread_create(&ss->thread, NULL, session_run, ss);
	if (error != 0)
		errc(1, error, "pthread_create");
	pthread_detach(ss->thread);
}

static void
session_end(struct session *ss)
{

	LIST_REMOVE(ss, link);
	ss->ending = true;
	pthread_cond_signal(&ss->cond);
}

/* A message from the device; it's this function's to free. */
static void
deliver(struct message *m)
{
	struct session *ss, *next;

	pthread_mutex_lock(&lock);
	switch (m->h.kind) {
	case PVV_REGISTERED:
		if (m->h.length == PVV_UUID_SIZE)
			session_new(m->h.conn, m->data);
		break;
	case PVV_DEREGISTERED:
		if (m->h.length == PVV_UUID_SIZE &&
		    (ss = session_find(m->h.conn, m->data)) != NULL)
			session_end(ss);
		break;
	case PVV_CLOSED:
		LIST_FOREACH_SAFE(ss, &sessions, link, next)
			if (ss->conn == m->h.conn)
				session_end(ss);
		break;
	case PVV_MESSAGE:
		if (m->h.length < HEADER)
			break;
		if (verbose != 0)
			dump(m, "from the guest:");
		if ((ss = session_find(m->h.conn, m->data + 16)) == NULL) {
			/* 'decs', the host's decoders, is no session's */
			struct session none = { .conn = m->h.conn };

			memcpy(none.uuid, m->data + 16, PVV_UUID_SIZE);
			reply(&none, m, ERR_UNSUPPORTED);
			break;
		}
		if (msg_flags(m) & FLAG_GUEST_REPLY) {
			if (ss->waiting == 0 ||
			    ss->waiting != msg_number(m) || ss->reply != NULL)
				break;
			ss->reply = m;
			m = NULL;
		} else {
			if (ss->queued >= QUEUE_MAX) {
				say("a session has %u messages waiting",
				    ss->queued);
				reply(ss, m, ERR_MALFUNCTION);
				break;
			}
			STAILQ_INSERT_TAIL(&ss->queue, m, link);
			ss->queued++;
			m = NULL;
		}
		pthread_cond_signal(&ss->cond);
		break;
	}
	pthread_mutex_unlock(&lock);
	free(m);
}

int
main(int argc, char **argv)
{
	const char *render = "/dev/dri/renderD128", *user = NULL;
	const struct passwd *pw;
	struct message *m;
	uint8_t *buf;
	ssize_t n;
	int c, error;

	while ((c = getopt(argc, argv, "d:u:v")) != -1) {
		switch (c) {
		case 'd':
			render = optarg;
			break;
		case 'u':
			user = optarg;
			break;
		case 'v':
			verbose++;
			break;
		default:
			fprintf(stderr, "usage: darwin-video-host [-d device] "
			    "[-u user] [-v]\n");
			return (2);
		}
	}
	signal(SIGPIPE, SIG_IGN);
	if (user != NULL) {
		/*
		 * Only the device needs root.  The videos are whatever macOS
		 * plays, so what parses them is no more than the user.
		 * (Without -u it is opened once VA-API works.)
		 */
		if ((dev = open("/dev/" PVV_DEVICE, O_RDWR | O_CLOEXEC)) < 0)
			err(1, "/dev/" PVV_DEVICE);
		if ((pw = getpwnam(user)) == NULL)
			errx(1, "no user %s", user);
		if (initgroups(user, pw->pw_gid) != 0 ||
		    setgid(pw->pw_gid) != 0 || setuid(pw->pw_uid) != 0)
			err(1, "becoming %s", user);
	}
	av_log_set_level(verbose != 0 ? AV_LOG_WARNING : AV_LOG_ERROR);
	error = av_hwdevice_ctx_create(&hw, AV_HWDEVICE_TYPE_VAAPI, render,
	    NULL, 0);
	if (error < 0)
		errx(1, "VA-API on %s: %s", render, av_err2str(error));
	if (dev < 0 &&
	    (dev = open("/dev/" PVV_DEVICE, O_RDWR | O_CLOEXEC)) < 0)
		err(1, "/dev/" PVV_DEVICE);
	/* untouched pages of it cost nothing */
	if ((buf = malloc(sizeof(struct pvv_msg) + PVV_SEND_MAX)) == NULL)
		err(1, NULL);
	say("attached");
	for (;;) {
		n = read(dev, buf, sizeof(struct pvv_msg) + PVV_SEND_MAX);
		if (n < 0 && errno == EINTR)
			continue;
		if (n < (ssize_t)sizeof(struct pvv_msg))
			err(1, "reading /dev/" PVV_DEVICE);
		n -= sizeof(struct pvv_msg);
		if ((m = malloc(sizeof(*m) + n)) == NULL)
			err(1, NULL);
		memcpy(&m->h, buf, sizeof(m->h));
		memcpy(m->data, buf + sizeof(m->h), n);
		if (m->h.length != (size_t)n)
			errx(1, "a message of %zd bytes says %u", n,
			    m->h.length);
		deliver(m);
	}
}
