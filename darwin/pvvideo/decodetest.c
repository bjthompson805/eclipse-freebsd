/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * darwin-video-host's decoding without macOS: a movie's own format description and
 * samples go through its config_read(), decoder_open() and decode(), and
 * each picture is compared with FFmpeg's on the CPU.  Every sample has to
 * give one, in the order of the samples (VideoToolbox's).
 *
 * Usage: decodetest FILE.mp4 ...	(sh darwin/pvvideo/decodetest.sh)
 */
#define	main	host_main
#include "darwin-video-host.c"
#undef main

#include <libavformat/avformat.h>

#define	PICTURES	400

/* The sample entry of the movie's video track, wherever it is in the file. */
static struct span
description(const char *path)
{
	static const uint32_t types[] = { 'avc1', 'hvc1', 'hev1', 'vp09',
	    'av01' };
	struct span s = { NULL, 0 };
	uint8_t *p;
	size_t i, j, n, size;
	FILE *f;

	if ((f = fopen(path, "rb")) == NULL)
		err(1, "%s", path);
	fseek(f, 0, SEEK_END);
	n = ftell(f);
	rewind(f);
	if ((p = malloc(n)) == NULL || fread(p, 1, n, f) != n)
		err(1, "%s", path);
	fclose(f);
	/* 'stsd', flags, a count, then the entry */
	for (i = 0; i + 100 < n; i++) {
		if (be32dec(p + i) != 'stsd')
			continue;
		size = be32dec(p + i + 12);
		for (j = 0; j < nitems(types); j++)
			if (be32dec(p + i + 16) == types[j] &&
			    size <= n - i - 12) {
				s.p = p + i + 12;
				s.n = size;
				return (s);
			}
	}
	return (s);
}

/* A picture's checksum, the same for NV12 and P010 as for planes of each. */
static uint64_t
sum(const AVFrame *f)
{
	const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(f->format);
	uint64_t h = 0xcbf29ce484222325;
	int c, i, x, y, w, rows, wide = d->comp[0].depth > 8, step;
	uint16_t val;

	for (c = 0; c < 3; c++) {
		w = c == 0 ? f->width : howmany(f->width, 2);
		rows = c == 0 ? f->height : howmany(f->height, 2);
		i = d->comp[c].plane;
		step = d->comp[c].step;
		for (y = 0; y < rows; y++)
			for (x = 0; x < w; x++) {
				const uint8_t *p = f->data[i] +
				    (ptrdiff_t)y * f->linesize[i] + x * step +
				    d->comp[c].offset;

				val = wide ? le16dec(p) >> d->comp[c].shift :
				    *p;
				h = (h ^ val) * 0x100000001b3;
			}
	}
	return (h);
}

static int
movie(const char *path)
{
	static struct { int64_t pts; uint64_t sum; bool have; } ref[PICTURES];
	struct session ss = { .conn = 1 };
	struct config cf;
	struct span s;
	AVFormatContext *in = NULL;
	AVCodecContext *c;
	AVPacket *pkt = av_packet_alloc();
	AVFrame *f = av_frame_alloc(), *m = av_frame_alloc();
	const AVCodec *codec;
	const char *name = strrchr(path, '/');
	int bad = 0, cpu = 0, error, i, none = 0, samples = 0, stream, n = 0;

	name = name != NULL ? name + 1 : path;
	s = description(path);
	if (s.p == NULL || (error = config_read(s, &cf)) != 0) {
		printf("%s: refused\n", name);
		return (1);
	}
	/* what it has to be, by presentation time */
	if (avformat_open_input(&in, path, NULL, NULL) < 0 ||
	    avformat_find_stream_info(in, NULL) < 0 ||
	    (stream = av_find_best_stream(in, AVMEDIA_TYPE_VIDEO, -1, -1,
	    NULL, 0)) < 0)
		errx(1, "%s: not read", path);
	codec = codec_id(cf.codec) == AV_CODEC_ID_AV1 ?
	    avcodec_find_decoder_by_name("libdav1d") :
	    avcodec_find_decoder(codec_id(cf.codec));
	c = avcodec_alloc_context3(codec);
	avcodec_parameters_to_context(c, in->streams[stream]->codecpar);
	if (avcodec_open2(c, codec, NULL) < 0)
		errx(1, "%s: no decoder", path);
	for (;;) {
		error = av_read_frame(in, pkt);
		if (error == 0 && pkt->stream_index != stream) {
			av_packet_unref(pkt);
			continue;
		}
		avcodec_send_packet(c, error == 0 ? pkt : NULL);
		av_packet_unref(pkt);
		while (avcodec_receive_frame(c, f) == 0 && n < PICTURES) {
			ref[n].pts = f->pts;
			ref[n].have = true;
			ref[n++].sum = sum(f);
		}
		if (error != 0 || n == PICTURES)
			break;
	}
	avcodec_free_context(&c);
	av_seek_frame(in, stream, 0, AVSEEK_FLAG_BACKWARD);

	if ((error = decoder_open(&ss, &cf)) != 0) {
		printf("%s: not opened: %d\n", name, error);
		return (1);
	}
	while (samples < n && av_read_frame(in, pkt) == 0) {
		if (pkt->stream_index != stream) {
			av_packet_unref(pkt);
			continue;
		}
		samples++;
		s.p = pkt->data;
		s.n = pkt->size;
		error = decode(&ss, s);
		if (error != 0)
			bad++;
		else if (ss.target->buf[0] == NULL)
			none++;
		else {
			av_frame_unref(m);
			if (ss.target->format != AV_PIX_FMT_VAAPI) {
				cpu++;
				av_frame_ref(m, ss.target);
			} else if (av_hwframe_transfer_data(m, ss.target,
			    0) < 0)
				bad++;
			m->width = MIN(m->width, (int)cf.width);
			m->height = MIN(m->height, (int)cf.height);
			for (i = 0; i < n; i++)
				if (ref[i].pts == pkt->pts)
					break;
			if (i < n && m->buf[0] != NULL && sum(m) != ref[i].sum)
				bad++;
		}
		av_packet_unref(pkt);
	}
	printf("%s: '%s' %ux%u, %d bits%s: %d samples, %d wrong, %d without a "
	    "picture, %d on the CPU\n", name, FCC(cf.codec), cf.width,
	    cf.height, cf.depth, cf.software ? ", film grain" : "", samples,
	    bad, none, cpu);
	decoder_close(&ss);
	avformat_close_input(&in);
	av_packet_free(&pkt);
	av_frame_free(&f);
	av_frame_free(&m);
	return (samples == 0 || bad != 0 || none != 0);
}

int
main(int argc, char **argv)
{
	int i, rc = 0;

	av_log_set_level(AV_LOG_ERROR);
	if (av_hwdevice_ctx_create(&hw, AV_HWDEVICE_TYPE_VAAPI,
	    "/dev/dri/renderD128", NULL, 0) < 0)
		errx(1, "no VA-API");
	for (i = 1; i < argc; i++)
		rc |= movie(argv[i]);
	return (rc);
}
