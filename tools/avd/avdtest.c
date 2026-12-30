/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * avdtest: an H.265 file through apple_avd(4)'s test device, a picture at a
 * time, each compared with FFmpeg's software decoding of it.
 *
 *	avdtest [-n PICTURES] [-o OUT.yuv] FILE.h265 REFERENCE.yuv
 *
 * FILE is a raw stream (Annex B).  REFERENCE is what FFmpeg makes of it, 8
 * bits as nv12 and 10 as p010le; tools/avd/test.sh makes both.  It is in the
 * order the pictures are shown in, so the stream is gone through twice: the
 * first time only for the pictures' order.  GStreamer's parser reads the
 * headers; the reference picture sets and lists are made here (H.265 8.3).
 *
 * The exit status is 0 if every picture was the same.
 */

#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define	GST_USE_UNSTABLE_API
#include <gst/codecparsers/gsth265parser.h>

#include <arm64/apple/v4l2/v4l2-controls.h>
#include <arm64/apple/avd/avd_test_ioctl.h>

#define	PICTURES	(V4L2_HEVC_DPB_ENTRIES_NUM_MAX + 1)
#define	SLICES		600
#define	ENTRIES		16384

/* The decoded picture buffer: slot n is the device's picture n. */
static struct {
	bool	used, longterm;
	int32_t	poc;
} dpb[PICTURES];

/* The picture being put together. */
static struct {
	bool	open;
	int	slot;
	struct v4l2_ctrl_hevc_sps sps;
	struct v4l2_ctrl_hevc_pps pps;
	struct v4l2_ctrl_hevc_decode_params decode;
	struct v4l2_ctrl_hevc_scaling_matrix scaling;
	struct v4l2_ctrl_hevc_slice_params slices[SLICES];
	uint32_t entries[ENTRIES];
	uint32_t nslices, nentries;
	uint8_t	*data;
	size_t	size, room;
	/* the reference picture sets, as indices into decode.dpb */
	uint8_t	before[16], after[16], lt[16];
	int	nbefore, nafter, nlt;
} pic;

static int	fd = -1;
static struct avd_test_setup setup;
/* the part of the coded picture that is shown, and compared */
static uint32_t	crop_x, crop_y, crop_w, crop_h, depth;
static uint8_t	*out;
static FILE	*ref, *save;
static long	limit = -1, count, bad;
static uint64_t	usec;
static int32_t	prev_tid0_poc;

/* The pictures in decoding order, from the first time through. */
static bool	dry;
static uint32_t	sequence;		/* counts the starts from 0 */
static struct order {
	uint32_t sequence;
	int32_t	poc;
	long	shown;			/* its place in the reference */
} *orders;
static long	norders;

static void
sps_controls(const GstH265SPS *s, struct v4l2_ctrl_hevc_sps *c)
{
	int top = s->max_sub_layers_minus1;

	memset(c, 0, sizeof(*c));
	c->video_parameter_set_id = s->vps_id;
	c->seq_parameter_set_id = s->id;
	c->pic_width_in_luma_samples = s->pic_width_in_luma_samples;
	c->pic_height_in_luma_samples = s->pic_height_in_luma_samples;
	c->bit_depth_luma_minus8 = s->bit_depth_luma_minus8;
	c->bit_depth_chroma_minus8 = s->bit_depth_chroma_minus8;
	c->log2_max_pic_order_cnt_lsb_minus4 =
	    s->log2_max_pic_order_cnt_lsb_minus4;
	c->sps_max_dec_pic_buffering_minus1 =
	    s->max_dec_pic_buffering_minus1[top];
	c->sps_max_num_reorder_pics = s->max_num_reorder_pics[top];
	c->sps_max_latency_increase_plus1 =
	    s->max_latency_increase_plus1[top];
	c->log2_min_luma_coding_block_size_minus3 =
	    s->log2_min_luma_coding_block_size_minus3;
	c->log2_diff_max_min_luma_coding_block_size =
	    s->log2_diff_max_min_luma_coding_block_size;
	c->log2_min_luma_transform_block_size_minus2 =
	    s->log2_min_transform_block_size_minus2;
	c->log2_diff_max_min_luma_transform_block_size =
	    s->log2_diff_max_min_transform_block_size;
	c->max_transform_hierarchy_depth_inter =
	    s->max_transform_hierarchy_depth_inter;
	c->max_transform_hierarchy_depth_intra =
	    s->max_transform_hierarchy_depth_intra;
	if (s->pcm_enabled_flag) {
		c->pcm_sample_bit_depth_luma_minus1 =
		    s->pcm_sample_bit_depth_luma_minus1;
		c->pcm_sample_bit_depth_chroma_minus1 =
		    s->pcm_sample_bit_depth_chroma_minus1;
		c->log2_min_pcm_luma_coding_block_size_minus3 =
		    s->log2_min_pcm_luma_coding_block_size_minus3;
		c->log2_diff_max_min_pcm_luma_coding_block_size =
		    s->log2_diff_max_min_pcm_luma_coding_block_size;
	}
	c->num_short_term_ref_pic_sets = s->num_short_term_ref_pic_sets;
	c->num_long_term_ref_pics_sps = s->num_long_term_ref_pics_sps;
	c->chroma_format_idc = s->chroma_format_idc;
	c->sps_max_sub_layers_minus1 = s->max_sub_layers_minus1;
#define	F(field, flag)	if (s->field) c->flags |= V4L2_HEVC_SPS_FLAG_##flag
	F(separate_colour_plane_flag, SEPARATE_COLOUR_PLANE);
	F(scaling_list_enabled_flag, SCALING_LIST_ENABLED);
	F(amp_enabled_flag, AMP_ENABLED);
	F(sample_adaptive_offset_enabled_flag, SAMPLE_ADAPTIVE_OFFSET);
	F(pcm_enabled_flag, PCM_ENABLED);
	F(pcm_loop_filter_disabled_flag, PCM_LOOP_FILTER_DISABLED);
	F(long_term_ref_pics_present_flag, LONG_TERM_REF_PICS_PRESENT);
	F(temporal_mvp_enabled_flag, SPS_TEMPORAL_MVP_ENABLED);
	F(strong_intra_smoothing_enabled_flag, STRONG_INTRA_SMOOTHING_ENABLED);
#undef F
}

static void
pps_controls(const GstH265PPS *p, struct v4l2_ctrl_hevc_pps *c)
{
	int i;

	memset(c, 0, sizeof(*c));
	c->pic_parameter_set_id = p->id;
	c->num_extra_slice_header_bits = p->num_extra_slice_header_bits;
	c->num_ref_idx_l0_default_active_minus1 =
	    p->num_ref_idx_l0_default_active_minus1;
	c->num_ref_idx_l1_default_active_minus1 =
	    p->num_ref_idx_l1_default_active_minus1;
	c->init_qp_minus26 = p->init_qp_minus26;
	c->diff_cu_qp_delta_depth = p->diff_cu_qp_delta_depth;
	c->pps_cb_qp_offset = p->cb_qp_offset;
	c->pps_cr_qp_offset = p->cr_qp_offset;
	c->pps_beta_offset_div2 = p->beta_offset_div2;
	c->pps_tc_offset_div2 = p->tc_offset_div2;
	c->log2_parallel_merge_level_minus2 =
	    p->log2_parallel_merge_level_minus2;
	if (p->tiles_enabled_flag) {
		c->num_tile_columns_minus1 = p->num_tile_columns_minus1;
		c->num_tile_rows_minus1 = p->num_tile_rows_minus1;
		for (i = 0; i < 20; i++)
			c->column_width_minus1[i] = p->column_width_minus1[i];
		for (i = 0; i < 22; i++)
			c->row_height_minus1[i] = p->row_height_minus1[i];
	}
#define	F(field, flag)	if (p->field) c->flags |= V4L2_HEVC_PPS_FLAG_##flag
	F(dependent_slice_segments_enabled_flag,
	    DEPENDENT_SLICE_SEGMENT_ENABLED);
	F(output_flag_present_flag, OUTPUT_FLAG_PRESENT);
	F(sign_data_hiding_enabled_flag, SIGN_DATA_HIDING_ENABLED);
	F(cabac_init_present_flag, CABAC_INIT_PRESENT);
	F(constrained_intra_pred_flag, CONSTRAINED_INTRA_PRED);
	F(transform_skip_enabled_flag, TRANSFORM_SKIP_ENABLED);
	F(cu_qp_delta_enabled_flag, CU_QP_DELTA_ENABLED);
	F(slice_chroma_qp_offsets_present_flag,
	    PPS_SLICE_CHROMA_QP_OFFSETS_PRESENT);
	F(weighted_pred_flag, WEIGHTED_PRED);
	F(weighted_bipred_flag, WEIGHTED_BIPRED);
	F(transquant_bypass_enabled_flag, TRANSQUANT_BYPASS_ENABLED);
	F(tiles_enabled_flag, TILES_ENABLED);
	F(entropy_coding_sync_enabled_flag, ENTROPY_CODING_SYNC_ENABLED);
	F(loop_filter_across_tiles_enabled_flag,
	    LOOP_FILTER_ACROSS_TILES_ENABLED);
	F(loop_filter_across_slices_enabled_flag,
	    PPS_LOOP_FILTER_ACROSS_SLICES_ENABLED);
	F(deblocking_filter_override_enabled_flag,
	    DEBLOCKING_FILTER_OVERRIDE_ENABLED);
	F(deblocking_filter_disabled_flag, PPS_DISABLE_DEBLOCKING_FILTER);
	F(lists_modification_present_flag, LISTS_MODIFICATION_PRESENT);
	F(slice_segment_header_extension_present_flag,
	    SLICE_SEGMENT_HEADER_EXTENSION_PRESENT);
	F(deblocking_filter_control_present_flag,
	    DEBLOCKING_FILTER_CONTROL_PRESENT);
	F(uniform_spacing_flag, UNIFORM_SPACING);
#undef F
}

/* The default lists (tables 7-5 and 7-6), which the parser leaves out. */
static const uint8_t default_intra[64] = {
	16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 17, 16, 17, 16, 17, 18,
	17, 18, 18, 17, 18, 21, 19, 20, 21, 20, 19, 21, 24, 22, 22, 24,
	24, 22, 22, 24, 25, 25, 27, 30, 27, 25, 25, 29, 31, 35, 35, 31,
	29, 36, 41, 44, 41, 36, 47, 54, 54, 47, 65, 70, 65, 88, 88, 115
};
static const uint8_t default_inter[64] = {
	16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 17, 17, 17, 17, 17, 18,
	18, 18, 18, 18, 18, 20, 20, 20, 20, 20, 20, 20, 24, 24, 24, 24,
	24, 24, 24, 24, 25, 25, 25, 25, 25, 25, 25, 28, 28, 28, 28, 28,
	28, 33, 33, 33, 33, 33, 41, 41, 41, 41, 54, 54, 54, 71, 71, 91
};

static void
default_scaling(GstH265ScalingList *l)
{
	const uint8_t *list;
	int i;

	memset(l, 0, sizeof(*l));
	for (i = 0; i < 6; i++) {
		list = i < 3 ? default_intra : default_inter;
		memset(l->scaling_lists_4x4[i], 16, 16);
		memcpy(l->scaling_lists_8x8[i], list, 64);
		memcpy(l->scaling_lists_16x16[i], list, 64);
		l->scaling_list_dc_coef_minus8_16x16[i] = 8;
	}
	for (i = 0; i < 2; i++) {
		memcpy(l->scaling_lists_32x32[i], i == 0 ? default_intra :
		    default_inter, 64);
		l->scaling_list_dc_coef_minus8_32x32[i] = 8;
	}
}

/* The lists in raster order, as the controls have them. */
static void
scaling_controls(const GstH265SPS *s, const GstH265PPS *p,
    struct v4l2_ctrl_hevc_scaling_matrix *c)
{
	GstH265ScalingList defaults;
	const GstH265ScalingList *l;
	int i;

	memset(c, 0, sizeof(*c));
	if (!s->scaling_list_enabled_flag)
		return;
	default_scaling(&defaults);
	l = p->scaling_list_data_present_flag ? &p->scaling_list :
	    s->scaling_list_data_present_flag ? &s->scaling_list : &defaults;
	for (i = 0; i < 6; i++) {
		gst_h265_quant_matrix_4x4_get_raster_from_uprightdiagonal(
		    c->scaling_list_4x4[i], l->scaling_lists_4x4[i]);
		gst_h265_quant_matrix_8x8_get_raster_from_uprightdiagonal(
		    c->scaling_list_8x8[i], l->scaling_lists_8x8[i]);
		gst_h265_quant_matrix_16x16_get_raster_from_uprightdiagonal(
		    c->scaling_list_16x16[i], l->scaling_lists_16x16[i]);
		c->scaling_list_dc_coef_16x16[i] =
		    l->scaling_list_dc_coef_minus8_16x16[i] + 8;
	}
	for (i = 0; i < 2; i++) {
		gst_h265_quant_matrix_32x32_get_raster_from_uprightdiagonal(
		    c->scaling_list_32x32[i], l->scaling_lists_32x32[i]);
		c->scaling_list_dc_coef_32x32[i] =
		    l->scaling_list_dc_coef_minus8_32x32[i] + 8;
	}
}

/* The picture with this order count (or its low bits), as an entry. */
static uint8_t
find_ref(int32_t poc, int32_t mask, bool longterm)
{
	struct v4l2_ctrl_hevc_decode_params *d = &pic.decode;
	int i, j;

	for (i = 0; i < PICTURES; i++)
		if (dpb[i].used && i != pic.slot &&
		    (dpb[i].poc & mask) == (poc & mask))
			break;
	if (i == PICTURES) {
		warnx("picture %ld: no reference with order count %d", count,
		    poc);
		return (0xff);
	}
	if (longterm)
		dpb[i].longterm = true;
	for (j = 0; j < d->num_active_dpb_entries; j++)
		if (d->dpb[j].timestamp == (uint64_t)i)
			return (j);
	if (j == V4L2_HEVC_DPB_ENTRIES_NUM_MAX)
		errx(1, "too many references");
	d->dpb[j].timestamp = i;
	d->dpb[j].pic_order_cnt_val = dpb[i].poc;
	d->dpb[j].flags = longterm ? V4L2_HEVC_DPB_ENTRY_LONG_TERM_REFERENCE :
	    0;
	d->num_active_dpb_entries++;
	return (j);
}

/* 8.3.1 and 8.3.2: the picture's order count and its reference sets. */
static void
begin_picture(const GstH265NalUnit *nal, const GstH265SliceHdr *h)
{
	const GstH265SPS *s = h->pps->sps;
	const GstH265ShortTermRefPicSet *st;
	struct v4l2_ctrl_hevc_decode_params *d = &pic.decode;
	bool idr, irap, keep[PICTURES] = { false };
	int32_t lsb, max, msb, poc, prev_lsb, prev_msb, delta, prev_delta, lt;
	uint8_t e;
	int i;

	irap = nal->type >= GST_H265_NAL_SLICE_BLA_W_LP && nal->type <= 23;
	idr = nal->type == GST_H265_NAL_SLICE_IDR_W_RADL ||
	    nal->type == GST_H265_NAL_SLICE_IDR_N_LP;
	max = 1 << (s->log2_max_pic_order_cnt_lsb_minus4 + 4);
	lsb = idr ? 0 : h->pic_order_cnt_lsb;
	prev_lsb = prev_tid0_poc & (max - 1);
	prev_msb = prev_tid0_poc - prev_lsb;
	if (irap && (idr || count == 0 || nal->type <= 18)) {
		msb = 0;
		sequence++;
	} else if (lsb < prev_lsb && prev_lsb - lsb >= max / 2)
		msb = prev_msb + max;
	else if (lsb > prev_lsb && lsb - prev_lsb > max / 2)
		msb = prev_msb - max;
	else
		msb = prev_msb;
	poc = msb + lsb;
	/* not RASL, RADL or a picture of a sub-layer nothing refers to */
	if (nal->temporal_id_plus1 == 1 && !(nal->type >= 6 && nal->type <= 9) &&
	    !(nal->type <= 14 && nal->type % 2 == 0))
		prev_tid0_poc = poc;

	memset(d, 0, sizeof(*d));
	pic.nslices = pic.nentries = pic.size = 0;
	pic.nbefore = pic.nafter = pic.nlt = 0;
	pic.slot = -1;
	d->pic_order_cnt_val = poc;
	if (irap)
		d->flags |= V4L2_HEVC_DECODE_PARAM_FLAG_IRAP_PIC;
	if (idr) {
		d->flags |= V4L2_HEVC_DECODE_PARAM_FLAG_IDR_PIC;
		memset(dpb, 0, sizeof(dpb));
	} else {
		/* the long-term ones first: a short-term one has all bits */
		prev_delta = 0;
		for (i = 0; i < h->num_long_term_sps + h->num_long_term_pics;
		    i++) {
			bool used;

			if (i < h->num_long_term_sps) {
				lt = s->lt_ref_pic_poc_lsb_sps[h->lt_idx_sps[i]];
				used = s->used_by_curr_pic_lt_sps_flag[
				    h->lt_idx_sps[i]];
			} else {
				lt = h->poc_lsb_lt[i];
				used = h->used_by_curr_pic_lt_flag[i];
			}
			delta = h->delta_poc_msb_cycle_lt[i];
			if (i != 0 && i != h->num_long_term_sps)
				delta += prev_delta;
			prev_delta = delta;
			if (h->delta_poc_msb_present_flag[i])
				lt += poc - delta * max - lsb;
			e = find_ref(lt, h->delta_poc_msb_present_flag[i] ?
			    -1 : max - 1, true);
			if (e != 0xff)
				keep[d->dpb[e].timestamp] = true;
			if (used)
				pic.lt[pic.nlt++] = e;
		}
		st = h->short_term_ref_pic_set_sps_flag ?
		    &s->short_term_ref_pic_set[h->short_term_ref_pic_set_idx] :
		    &h->short_term_ref_pic_sets;
		for (i = 0; i < st->NumNegativePics; i++) {
			e = find_ref(poc + st->DeltaPocS0[i], -1, false);
			if (e != 0xff)
				keep[d->dpb[e].timestamp] = true;
			if (st->UsedByCurrPicS0[i])
				pic.before[pic.nbefore++] = e;
		}
		for (i = 0; i < st->NumPositivePics; i++) {
			e = find_ref(poc + st->DeltaPocS1[i], -1, false);
			if (e != 0xff)
				keep[d->dpb[e].timestamp] = true;
			if (st->UsedByCurrPicS1[i])
				pic.after[pic.nafter++] = e;
		}
		for (i = 0; i < PICTURES; i++)
			if (!keep[i])
				memset(&dpb[i], 0, sizeof(dpb[i]));
	}
	d->num_poc_st_curr_before = pic.nbefore;
	d->num_poc_st_curr_after = pic.nafter;
	d->num_poc_lt_curr = pic.nlt;
	memcpy(d->poc_st_curr_before, pic.before, sizeof(pic.before));
	memcpy(d->poc_st_curr_after, pic.after, sizeof(pic.after));
	memcpy(d->poc_lt_curr, pic.lt, sizeof(pic.lt));

	for (i = 0; i < PICTURES && dpb[i].used; i++)
		;
	if (i == PICTURES)
		errx(1, "no picture is free");
	pic.slot = i;
	dpb[i].used = true;
	dpb[i].longterm = false;
	dpb[i].poc = poc;
	sps_controls(s, &pic.sps);
	pps_controls(h->pps, &pic.pps);
	scaling_controls(s, h->pps, &pic.scaling);
	pic.open = true;

	if (fd >= 0 || dry)
		return;
	depth = s->bit_depth_luma_minus8 + 8;
	setup.width = crop_w = s->pic_width_in_luma_samples;
	setup.height = crop_h = s->pic_height_in_luma_samples;
	if (s->conformance_window_flag) {
		crop_x = s->crop_rect_x;
		crop_y = s->crop_rect_y;
		crop_w = s->crop_rect_width;
		crop_h = s->crop_rect_height;
	}
	setup.bit_depth = depth;
	if ((fd = open("/dev/avd_test", O_RDWR)) < 0)
		err(1, "/dev/avd_test");
	if (ioctl(fd, AVD_TEST_SETUP, &setup) != 0)
		err(1, "%ux%u, %u bits", crop_w, crop_h, depth);
	printf("%ux%u, %u bits; rows of %u bytes, %u rows\n", crop_w, crop_h,
	    depth, setup.stride, setup.rows);
	if ((out = malloc(setup.picture_size)) == NULL)
		err(1, NULL);
}

/* 8.3.4: a list from the sets in this order, repeated, or as modified. */
static void
make_list(uint8_t list[16], int active, const uint8_t *a, int na,
    const uint8_t *b, int nb, bool modified, const guint32 *entries)
{
	uint8_t temp[48];
	int i, n, total = na + nb + pic.nlt;

	memset(list, 0xff, 16);
	if (total == 0)
		return;
	for (n = 0; n < active || n < total;) {
		for (i = 0; i < na && n < 48; i++)
			temp[n++] = a[i];
		for (i = 0; i < nb && n < 48; i++)
			temp[n++] = b[i];
		for (i = 0; i < pic.nlt && n < 48; i++)
			temp[n++] = pic.lt[i];
	}
	for (i = 0; i < active && i < 16; i++)
		list[i] = temp[modified ? entries[i] : (guint32)i];
}

static void
add_slice(const GstH265NalUnit *nal, const GstH265SliceHdr *h)
{
	const GstH265PredWeightTable *w = &h->pred_weight_table;
	struct v4l2_ctrl_hevc_slice_params *c;
	struct v4l2_hevc_pred_weight_table *t;
	int32_t half;
	uint32_t i;
	int j;

	if (pic.nslices == SLICES)
		errx(1, "too many slices");
	c = &pic.slices[pic.nslices++];
	memset(c, 0, sizeof(*c));
	if (pic.size + nal->size > pic.room) {
		pic.room = (pic.size + nal->size) * 2;
		if ((pic.data = realloc(pic.data, pic.room)) == NULL)
			err(1, NULL);
	}
	memcpy(pic.data + pic.size, nal->data + nal->offset, nal->size);
	pic.size += nal->size;

	/* the NAL unit and in it the slice's data, after the header */
	c->bit_size = nal->size * 8;
	c->data_byte_offset = nal->header_bytes + (h->header_size + 7) / 8 +
	    h->n_emulation_prevention_bytes;
	c->num_entry_point_offsets = h->num_entry_point_offsets;
	c->nal_unit_type = nal->type;
	c->nuh_temporal_id_plus1 = nal->temporal_id_plus1;
	c->slice_type = h->type;
	c->colour_plane_id = h->colour_plane_id;
	c->slice_pic_order_cnt = pic.decode.pic_order_cnt_val;
	c->num_ref_idx_l0_active_minus1 = h->num_ref_idx_l0_active_minus1;
	c->num_ref_idx_l1_active_minus1 = h->num_ref_idx_l1_active_minus1;
	c->collocated_ref_idx = h->collocated_ref_idx;
	c->five_minus_max_num_merge_cand = h->five_minus_max_num_merge_cand;
	c->slice_qp_delta = h->qp_delta;
	c->slice_cb_qp_offset = h->cb_qp_offset;
	c->slice_cr_qp_offset = h->cr_qp_offset;
	c->slice_beta_offset_div2 = h->beta_offset_div2;
	c->slice_tc_offset_div2 = h->tc_offset_div2;
	c->slice_segment_addr = h->segment_address;
	c->short_term_ref_pic_set_size = h->short_term_ref_pic_set_size;
	c->long_term_ref_pic_set_size = h->long_term_ref_pic_set_size;
#define	F(field, flag)	if (h->field) \
	    c->flags |= V4L2_HEVC_SLICE_PARAMS_FLAG_##flag
	F(sao_luma_flag, SLICE_SAO_LUMA);
	F(sao_chroma_flag, SLICE_SAO_CHROMA);
	F(temporal_mvp_enabled_flag, SLICE_TEMPORAL_MVP_ENABLED);
	F(mvd_l1_zero_flag, MVD_L1_ZERO);
	F(cabac_init_flag, CABAC_INIT);
	F(collocated_from_l0_flag, COLLOCATED_FROM_L0);
	F(use_integer_mv_flag, USE_INTEGER_MV);
	F(deblocking_filter_disabled_flag, SLICE_DEBLOCKING_FILTER_DISABLED);
	F(loop_filter_across_slices_enabled_flag,
	    SLICE_LOOP_FILTER_ACROSS_SLICES_ENABLED);
	F(dependent_slice_segment_flag, DEPENDENT_SLICE_SEGMENT);
#undef F
	for (i = 0; i < h->num_entry_point_offsets; i++) {
		if (pic.nentries == ENTRIES)
			errx(1, "too many entry points");
		pic.entries[pic.nentries++] = h->entry_point_offset_minus1[i] +
		    1;
	}
	if (c->slice_type == V4L2_HEVC_SLICE_TYPE_I)
		return;

	make_list(c->ref_idx_l0, c->num_ref_idx_l0_active_minus1 + 1,
	    pic.before, pic.nbefore, pic.after, pic.nafter,
	    h->ref_pic_list_modification.ref_pic_list_modification_flag_l0,
	    h->ref_pic_list_modification.list_entry_l0);
	if (c->slice_type == V4L2_HEVC_SLICE_TYPE_B)
		make_list(c->ref_idx_l1, c->num_ref_idx_l1_active_minus1 + 1,
		    pic.after, pic.nafter, pic.before, pic.nbefore,
		    h->ref_pic_list_modification.
		    ref_pic_list_modification_flag_l1,
		    h->ref_pic_list_modification.list_entry_l1);

	t = &c->pred_weight_table;
	t->luma_log2_weight_denom = w->luma_log2_weight_denom;
	t->delta_chroma_log2_weight_denom = w->delta_chroma_log2_weight_denom;
	half = 128;
	for (i = 0; i < 15; i++) {
		int cd = w->luma_log2_weight_denom +
		    w->delta_chroma_log2_weight_denom;

#define	W(l)								\
		if (w->luma_weight_##l##_flag[i]) {			\
			t->delta_luma_weight_##l[i] =			\
			    w->delta_luma_weight_##l[i];		\
			t->luma_offset_##l[i] = w->luma_offset_##l[i];	\
		}							\
		if (w->chroma_weight_##l##_flag[i])			\
			for (j = 0; j < 2; j++) {			\
				int d = w->delta_chroma_weight_##l[i][j]; \
				int o = half + w->			\
				    delta_chroma_offset_##l[i][j] -	\
				    ((half * ((1 << cd) + d)) >> cd);	\
									\
				t->delta_chroma_weight_##l[i][j] = d;	\
				t->chroma_offset_##l[i][j] =		\
				    o < -128 ? -128 : o > 127 ? 127 : o; \
			}
		W(l0)
		W(l1)
#undef W
	}
}

/* The picture's part that the stream shows as coded, against the file's. */
static void
compare(void)
{
	size_t bytes = depth > 8 ? 2 : 1, row = crop_w * bytes, i, first = 0;
	uint32_t y, rows = crop_h * 3 / 2, wrong = 0;
	uint8_t *want, *got;

	if ((want = malloc(row)) == NULL)
		err(1, NULL);
	if (fseeko(ref, (off_t)orders[count].shown * row * rows,
	    SEEK_SET) != 0)
		err(1, "the reference");
	for (y = 0; y < rows; y++) {
		got = out + (y < crop_h ? crop_y + y :
		    setup.rows + crop_y / 2 + y - crop_h) *
		    (size_t)setup.stride + crop_x * bytes;
		if (save != NULL)
			fwrite(got, 1, row, save);
		if (fread(want, 1, row, ref) != row)
			errx(1, "picture %ld: the reference ends", count);
		if (memcmp(want, got, row) != 0 && wrong++ == 0) {
			for (i = 0; want[i] == got[i]; i++)
				;
			first = i / bytes;
			printf("picture %ld: first difference in %s row %u, "
			    "column %zu: %#x, not %#x\n", count,
			    y < crop_h ? "luma" : "chroma",
			    y < crop_h ? y : y - crop_h, first, got[i],
			    want[i]);
		}
	}
	if (wrong != 0) {
		printf("picture %ld (order count %d, %u slices of type %u): "
		    "%u of %u rows differ\n", count,
		    pic.decode.pic_order_cnt_val, pic.nslices,
		    pic.slices[0].slice_type, wrong, rows);
		bad++;
	}
	free(want);
}

static void
end_picture(void)
{
	struct avd_test_hevc a;

	if (!pic.open)
		return;
	pic.open = false;
	if (dry) {
		if (norders % 1024 == 0 && (orders = reallocarray(orders,
		    norders + 1024, sizeof(*orders))) == NULL)
			err(1, NULL);
		orders[norders].sequence = sequence;
		orders[norders++].poc = pic.decode.pic_order_cnt_val;
		count++;
		return;
	}
	memset(&a, 0, sizeof(a));
	a.sps = &pic.sps;
	a.pps = &pic.pps;
	a.decode = &pic.decode;
	a.scaling = &pic.scaling;
	a.slices = pic.slices;
	a.entry_points = pic.entries;
	a.data = pic.data;
	a.out = out;
	a.num_slices = pic.nslices;
	a.num_entry_points = pic.nentries;
	a.data_size = pic.size;
	a.picture = pic.slot;
	if (ioctl(fd, AVD_TEST_HEVC, &a) != 0)
		err(1, "picture %ld (%u slices, %zu bytes)", count,
		    pic.nslices, pic.size);
	usec += a.usec;
	compare();
	count++;
}

/* The stream, up to max pictures of it (all, if negative). */
static void
go_through(const uint8_t *data, size_t size, long max)
{
	GstH265Parser *parser;
	GstH265ParserResult r;
	GstH265NalUnit nal;
	GstH265SliceHdr h;
	GstH265VPS vps;
	GstH265SPS *sps;
	GstH265PPS *pps;
	size_t at;

	count = 0;
	sequence = 0;
	prev_tid0_poc = 0;
	memset(dpb, 0, sizeof(dpb));
	pic.open = false;
	parser = gst_h265_parser_new();
	for (at = 0; at < size && (max < 0 || count < max);
	    at = nal.offset + nal.size) {
		r = gst_h265_parser_identify_nalu(parser, data, at, size,
		    &nal);
		if (r == GST_H265_PARSER_NO_NAL)
			break;
		if (r != GST_H265_PARSER_OK && r != GST_H265_PARSER_NO_NAL_END)
			errx(1, "byte %zu: not a NAL unit (%d)", at, r);
		if (nal.type <= GST_H265_NAL_SLICE_CRA_NUT) {
			memset(&h, 0, sizeof(h));
			r = gst_h265_parser_parse_slice_hdr(parser, &nal, &h);
			if (r != GST_H265_PARSER_OK)
				errx(1, "byte %zu: slice header: %d", at, r);
			if (h.first_slice_segment_in_pic_flag) {
				end_picture();
				if (max >= 0 && count >= max)
					break;
				begin_picture(&nal, &h);
			}
			add_slice(&nal, &h);
			gst_h265_slice_hdr_free(&h);
			continue;
		}
		end_picture();
		/* (large, and kept by the parser as copies) */
		switch (nal.type) {
		case GST_H265_NAL_VPS:
			r = gst_h265_parser_parse_vps(parser, &nal, &vps);
			break;
		case GST_H265_NAL_SPS:
			sps = calloc(1, sizeof(*sps));
			r = gst_h265_parser_parse_sps(parser, &nal, sps, TRUE);
			free(sps);
			break;
		case GST_H265_NAL_PPS:
			pps = calloc(1, sizeof(*pps));
			r = gst_h265_parser_parse_pps(parser, &nal, pps);
			free(pps);
			break;
		default:
			r = GST_H265_PARSER_OK;
			break;
		}
		if (r != GST_H265_PARSER_OK)
			errx(1, "byte %zu: NAL unit of type %d: %d", at,
			    nal.type, r);
	}
	if (max < 0 || count < max)
		end_picture();
	gst_h265_parser_free(parser);
}

static int
by_order(const void *a, const void *b)
{
	const struct order *x = orders + *(const long *)a;
	const struct order *y = orders + *(const long *)b;

	if (x->sequence != y->sequence)
		return (x->sequence < y->sequence ? -1 : 1);
	return ((x->poc > y->poc) - (x->poc < y->poc));
}

int
main(int argc, char **argv)
{
	struct stat st;
	uint8_t *data;
	long i, *sorted;
	int c, in;

	while ((c = getopt(argc, argv, "n:o:")) != -1)
		switch (c) {
		case 'n':
			limit = strtol(optarg, NULL, 10);
			break;
		case 'o':
			if ((save = fopen(optarg, "w")) == NULL)
				err(1, "%s", optarg);
			break;
		default:
			goto usage;
		}
	if (argc - optind != 2) {
usage:
		fprintf(stderr, "usage: avdtest [-n PICTURES] [-o OUT.yuv] "
		    "FILE.h265 REFERENCE.yuv\n");
		return (2);
	}
	if ((in = open(argv[optind], O_RDONLY)) < 0 || fstat(in, &st) != 0)
		err(1, "%s", argv[optind]);
	data = mmap(NULL, st.st_size, PROT_READ, MAP_PRIVATE, in, 0);
	if (data == MAP_FAILED)
		err(1, "%s", argv[optind]);
	if ((ref = fopen(argv[optind + 1], "r")) == NULL)
		err(1, "%s", argv[optind + 1]);

	dry = true;
	go_through(data, st.st_size, -1);
	if ((sorted = calloc(norders + 1, sizeof(*sorted))) == NULL)
		err(1, NULL);
	for (i = 0; i < norders; i++)
		sorted[i] = i;
	qsort(sorted, norders, sizeof(*sorted), by_order);
	for (i = 0; i < norders; i++)
		orders[sorted[i]].shown = i;
	dry = false;
	if (limit == 0) {
		/* (the stream alone, without the decoder) */
		printf("%ld pictures\n", norders);
		return (0);
	}
	go_through(data, st.st_size, limit);
	if (save != NULL)
		fclose(save);
	if (count == 0)
		errx(1, "no pictures");
	printf("%ld pictures, %ld wrong; %.2f ms a picture in the decoder\n",
	    count, bad, usec / 1000.0 / count);
	return (bad != 0);
}
