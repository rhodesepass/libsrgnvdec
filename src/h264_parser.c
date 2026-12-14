/*
 * H.264 SPS/PPS/slice parser + POC + V4L2 control filling. See h264_parser.h.
 *
 * Slice-header bit accounting (header_bit_size, pic_order_cnt_bit_size,
 * dec_ref_pic_marking_bit_size) follows gst-plugins-bad's gsth264parser.c /
 * gstv4l2codech264dec.c exactly.
 */

#include "h264_parser.h"

#include <string.h>

#include "bitreader.h"
#include "h264_ctrls.h"

void h264_parser_init(struct h264_parser *p)
{
	memset(p, 0, sizeof(*p));
}

void h264_parser_reset_poc(struct h264_parser *p)
{
	p->prev_poc_msb = 0;
	p->prev_poc_lsb = 0;
	p->prev_frame_num = 0;
	p->prev_frame_num_offset = 0;
	p->have_prev = false;
}

const struct h264_sps *h264_parser_get_sps(const struct h264_parser *p, int id)
{
	if (id < 0 || id >= 32 || !p->sps[id].valid)
		return NULL;
	return &p->sps[id];
}

const struct h264_pps *h264_parser_get_pps(const struct h264_parser *p, int id)
{
	if (id < 0 || id >= 256 || !p->pps[id].valid)
		return NULL;
	return &p->pps[id];
}

/*
 * Scaling lists (H.264 7.3.2.1.1.1 / 8.5.9). The bitstream carries values in
 * up-right zig-zag scan order; V4L2 (v4l2_ctrl_h264_scaling_matrix) expects
 * raster order, mirroring gst's gst_h264_quant_matrix_*_get_raster_from_zigzag.
 * Default matrices below are in zig-zag order, as listed in spec Table 7-3.
 */
static const uint8_t default_4x4_intra[16] = {
	6, 13, 13, 20, 20, 20, 28, 28, 28, 28, 32, 32, 32, 37, 37, 42,
};
static const uint8_t default_4x4_inter[16] = {
	10, 14, 14, 20, 20, 20, 24, 24, 24, 24, 27, 27, 27, 30, 30, 34,
};
static const uint8_t default_8x8_intra[64] = {
	 6, 10, 10, 13, 11, 13, 16, 16, 16, 16, 18, 18, 18, 18, 18, 23,
	23, 23, 23, 23, 23, 25, 25, 25, 25, 25, 25, 25, 27, 27, 27, 27,
	27, 27, 27, 27, 29, 29, 29, 29, 29, 29, 29, 31, 31, 31, 31, 31,
	31, 33, 33, 33, 33, 33, 36, 36, 36, 36, 38, 38, 38, 40, 40, 42,
};
static const uint8_t default_8x8_inter[64] = {
	 9, 13, 13, 15, 13, 15, 17, 17, 17, 17, 19, 19, 19, 19, 19, 21,
	21, 21, 21, 21, 21, 22, 22, 22, 22, 22, 22, 22, 24, 24, 24, 24,
	24, 24, 24, 24, 25, 25, 25, 25, 25, 25, 25, 27, 27, 27, 27, 27,
	27, 28, 28, 28, 28, 28, 30, 30, 30, 30, 32, 32, 32, 33, 33, 35,
};
static const uint8_t zigzag_4x4[16] = {
	0, 1, 4, 8, 5, 2, 3, 6, 9, 12, 13, 10, 7, 11, 14, 15,
};
static const uint8_t zigzag_8x8[64] = {
	 0,  1,  8, 16,  9,  2,  3, 10, 17, 24, 32, 25, 18, 11,  4,  5,
	12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13,  6,  7, 14, 21, 28,
	35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
	58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
};

static void scan_to_raster(const uint8_t *scan, uint8_t *raster,
			   const uint8_t *zz, unsigned int size)
{
	unsigned int k;

	for (k = 0; k < size; k++)
		raster[zz[k]] = scan[k];
}

/* Parse one scaling_list() into scan-order `out`. Sets *use_default when the
 * default-matrix escape (nextScale==0 at j==0) fires. */
static void parse_scaling_list(struct bitreader *br, uint8_t *out,
			       unsigned int size, bool *use_default)
{
	int last_scale = 8, next_scale = 8, cur;
	unsigned int j;

	*use_default = false;

	for (j = 0; j < size; j++) {
		if (next_scale != 0) {
			int delta = br_se_v(br);
			/* delta 是码流里的 se_v，畸形流可给到近 INT_MAX；结果本是 mod 256，
			 * 用 int64 中间量算完再截回，避免有符号溢出 UB(h264 fuzz 回归) */
			next_scale = (int)(((int64_t)last_scale + delta + 256) % 256);
			if (j == 0 && next_scale == 0)
				*use_default = true;
		}
		cur = (next_scale == 0) ? last_scale : next_scale;
		out[j] = (uint8_t)cur;
		last_scale = cur;
	}
}

static void set_default_4x4(uint8_t dst[16], unsigned int i)
{
	scan_to_raster(i < 3 ? default_4x4_intra : default_4x4_inter,
		       dst, zigzag_4x4, 16);
}

static void set_default_8x8(uint8_t dst[64], unsigned int idx)
{
	scan_to_raster((idx & 1) ? default_8x8_inter : default_8x8_intra,
		       dst, zigzag_8x8, 64);
}

/*
 * Derive all scaling lists for an SPS (fall-back rule set A) or PPS (rule set
 * B). For PPS, `sps` supplies rule-B references (NULL/seq-absent -> defaults).
 * Stored raster order into out4x4/out8x8.
 */
static void parse_scaling_lists(struct bitreader *br, bool transform_8x8,
				uint8_t chroma_format_idc,
				uint8_t out4x4[6][16], uint8_t out8x8[6][64],
				const struct h264_sps *sps)
{
	unsigned int n8x8 = (chroma_format_idc == 3) ? 6 : 2;
	bool seq_present = sps && sps->seq_scaling_matrix_present_flag;
	uint8_t scan[64];
	bool present, use_default;
	unsigned int i;

	for (i = 0; i < 6; i++) {
		present = br_u1(br);	/* scaling_list_present_flag[i] */
		if (present) {
			parse_scaling_list(br, scan, 16, &use_default);
			if (use_default)
				set_default_4x4(out4x4[i], i);
			else
				scan_to_raster(scan, out4x4[i], zigzag_4x4, 16);
		} else if (i == 0) {
			if (seq_present)
				memcpy(out4x4[0], sps->scaling_list_4x4[0], 16);
			else
				set_default_4x4(out4x4[0], 0);
		} else if (i == 3) {
			if (seq_present)
				memcpy(out4x4[3], sps->scaling_list_4x4[3], 16);
			else
				set_default_4x4(out4x4[3], 3);
		} else {
			memcpy(out4x4[i], out4x4[i - 1], 16);
		}
	}

	if (!transform_8x8)
		return;

	for (i = 0; i < n8x8; i++) {
		present = br_u1(br);
		if (present) {
			parse_scaling_list(br, scan, 64, &use_default);
			if (use_default)
				set_default_8x8(out8x8[i], i);
			else
				scan_to_raster(scan, out8x8[i], zigzag_8x8, 64);
		} else if (i == 0) {
			if (seq_present)
				memcpy(out8x8[0], sps->scaling_list_8x8[0], 64);
			else
				set_default_8x8(out8x8[0], 0);
		} else if (i == 1) {
			if (seq_present)
				memcpy(out8x8[1], sps->scaling_list_8x8[1], 64);
			else
				set_default_8x8(out8x8[1], 1);
		} else {
			memcpy(out8x8[i], out8x8[i - 2], 64);
		}
	}
}

/* 在写入紧凑的 UAPI 字段之前检查原值，以免截断成另一个有效参数。 */
static uint32_t ue_max(struct bitreader *br, uint32_t max)
{
	uint32_t v = br_ue_v(br);
	if (v > max) {
		br->failed = true;
		return 0;
	}
	return v;
}

static int32_t se_range(struct bitreader *br, int32_t min, int32_t max)
{
	int32_t v = br_se_v(br);
	if (v < min || v > max) {
		br->failed = true;
		return 0;
	}
	return v;
}

static void skip_hrd_parameters(struct bitreader *br)
{
	uint32_t cpb_cnt_minus1 = ue_max(br, 31);
	unsigned int i;

	br_u(br, 8);			/* bit_rate_scale + cpb_size_scale */
	for (i = 0; i <= cpb_cnt_minus1 && i < 32; i++) {
		br_ue_v(br);		/* bit_rate_value_minus1 */
		br_ue_v(br);		/* cpb_size_value_minus1 */
		br_u1(br);		/* cbr_flag */
	}
	br_u(br, 20);			/* 4 个 5bit 长度字段 */
}

/*
 * VUI 只取 bitstream_restriction 的 DPB 上限(决定 capture buffer 数)，
 * 其余全部跳读。
 */
static void parse_vui(struct bitreader *br, struct h264_sps *s)
{
	bool nal_hrd, vcl_hrd;
	uint32_t reorder, dec_buf;

	if (br_u1(br)) {		/* aspect_ratio_info_present */
		if (br_u(br, 8) == 255)	/* Extended_SAR */
			br_u(br, 32);
	}
	if (br_u1(br))			/* overscan_info_present */
		br_u1(br);
	if (br_u1(br)) {		/* video_signal_type_present */
		br_u(br, 4);		/* video_format + full_range */
		if (br_u1(br))		/* colour_description_present */
			br_u(br, 24);
	}
	if (br_u1(br)) {		/* chroma_loc_info_present */
		br_ue_v(br);
		br_ue_v(br);
	}
	if (br_u1(br)) {		/* timing_info_present */
		br_u(br, 32);		/* num_units_in_tick */
		br_u(br, 32);		/* time_scale */
		br_u1(br);		/* fixed_frame_rate */
	}
	nal_hrd = br_u1(br);
	if (nal_hrd)
		skip_hrd_parameters(br);
	vcl_hrd = br_u1(br);
	if (vcl_hrd)
		skip_hrd_parameters(br);
	if (nal_hrd || vcl_hrd)
		br_u1(br);		/* low_delay_hrd */
	br_u1(br);			/* pic_struct_present */
	if (!br_u1(br))			/* bitstream_restriction */
		return;

	br_u1(br);			/* mv_over_pic_boundaries */
	br_ue_v(br);			/* max_bytes_per_pic_denom */
	br_ue_v(br);			/* max_bits_per_mb_denom */
	br_ue_v(br);			/* log2_max_mv_length_horizontal */
	br_ue_v(br);			/* log2_max_mv_length_vertical */
	reorder = br_ue_v(br);
	dec_buf = br_ue_v(br);

	if (dec_buf > 16 || reorder > dec_buf || dec_buf < s->max_num_ref_frames) {
		br->failed = true;
	} else if (dec_buf) {
		s->vui_max_num_reorder_frames = reorder;
		s->vui_max_dec_frame_buffering = dec_buf;
		s->vui_reorder_valid = true;
	}
}

int h264_parser_parse_param_nal(struct h264_parser *p, const struct nalu *n)
{
	unsigned int type = nalu_h264_type(n);
	struct bitreader br;

	if (n->size < 2 || (n->data[0] & 0x80) || !(n->data[0] & 0x60))
		return -1;

	/* parse RBSP after the 1-byte NAL header */
	br_init(&br, n->data + 1, n->size - 1);

	if (type == H264_NAL_SPS) {
		struct h264_sps s;
		uint32_t id;
		unsigned int i;

		memset(&s, 0, sizeof(s));
		s.profile_idc = br_u(&br, 8);
		s.constraint_set_flags = br_u(&br, 8); /* constraint flags + reserved */
		s.level_idc = br_u(&br, 8);
		id = br_ue_v(&br);
		if (id >= 32)
			return -1;
		s.seq_parameter_set_id = id;

		s.chroma_format_idc = 1;
		if (s.profile_idc == 100 || s.profile_idc == 110 ||
		    s.profile_idc == 122 || s.profile_idc == 244 ||
		    s.profile_idc == 44 || s.profile_idc == 83 ||
		    s.profile_idc == 86 || s.profile_idc == 118 ||
		    s.profile_idc == 128 || s.profile_idc == 138 ||
		    s.profile_idc == 139 || s.profile_idc == 134 ||
		    s.profile_idc == 135) {
			s.chroma_format_idc = ue_max(&br, 3);
			if (s.chroma_format_idc == 3)
				s.separate_colour_plane_flag = br_u1(&br);
			s.bit_depth_luma_minus8 = ue_max(&br, 6);
			s.bit_depth_chroma_minus8 = ue_max(&br, 6);
			s.qpprime_y_zero_transform_bypass_flag = br_u1(&br);
			s.seq_scaling_matrix_present_flag = br_u1(&br);
			if (s.seq_scaling_matrix_present_flag)
				parse_scaling_lists(&br, true, s.chroma_format_idc,
						    s.scaling_list_4x4,
						    s.scaling_list_8x8, NULL);
		}

		s.log2_max_frame_num_minus4 = ue_max(&br, 12);
		s.pic_order_cnt_type = ue_max(&br, 2);
		if (s.pic_order_cnt_type == 0) {
			s.log2_max_pic_order_cnt_lsb_minus4 = ue_max(&br, 12);
		} else if (s.pic_order_cnt_type == 1) {
			s.delta_pic_order_always_zero_flag = br_u1(&br);
			s.offset_for_non_ref_pic = br_se_v(&br);
			s.offset_for_top_to_bottom_field = br_se_v(&br);
			s.num_ref_frames_in_pic_order_cnt_cycle = ue_max(&br, 255);
			for (i = 0; i < s.num_ref_frames_in_pic_order_cnt_cycle &&
				    i < 255; i++)
				s.offset_for_ref_frame[i] = br_se_v(&br);
		}

		s.max_num_ref_frames = ue_max(&br, 16);
		s.gaps_in_frame_num_value_allowed_flag = br_u1(&br);
		s.pic_width_in_mbs_minus1 = ue_max(&br, UINT16_MAX);
		s.pic_height_in_map_units_minus1 = ue_max(&br, UINT16_MAX);
		s.frame_mbs_only_flag = br_u1(&br);
		if (!s.frame_mbs_only_flag)
			s.mb_adaptive_frame_field_flag = br_u1(&br);
		s.direct_8x8_inference_flag = br_u1(&br);
		s.frame_cropping_flag = br_u1(&br);
		if (s.frame_cropping_flag) {
			s.frame_crop_left_offset = br_ue_v(&br);
			s.frame_crop_right_offset = br_ue_v(&br);
			s.frame_crop_top_offset = br_ue_v(&br);
			s.frame_crop_bottom_offset = br_ue_v(&br);
		}
		if (br_u1(&br))		/* vui_parameters_present */
			parse_vui(&br, &s);

		if (!br_finish_rbsp(&br))
			return -1;
		s.valid = true;
		p->sps[s.seq_parameter_set_id] = s;
		return 0;
	}

	if (type == H264_NAL_PPS) {
		struct h264_pps pp;
		const struct h264_sps *sps;
		uint32_t id, sps_id;

		memset(&pp, 0, sizeof(pp));
		id = br_ue_v(&br);
		if (id >= 256)
			return -1;
		pp.pic_parameter_set_id = id;
		sps_id = br_ue_v(&br);
		if (sps_id >= 32)
			return -1;
		pp.seq_parameter_set_id = sps_id;
		sps = h264_parser_get_sps(p, sps_id);

		pp.entropy_coding_mode_flag = br_u1(&br);
		pp.bottom_field_pic_order_in_frame_present_flag = br_u1(&br);
		pp.num_slice_groups_minus1 = ue_max(&br, 7);
		if (pp.num_slice_groups_minus1)
			return SRGNVDEC_PARSE_UNSUPPORTED;
		pp.num_ref_idx_l0_default_active_minus1 = ue_max(&br, 31);
		pp.num_ref_idx_l1_default_active_minus1 = ue_max(&br, 31);
		pp.weighted_pred_flag = br_u1(&br);
		pp.weighted_bipred_idc = br_u(&br, 2);
		if (pp.weighted_bipred_idc == 3)
			return -1;
		pp.pic_init_qp_minus26 = se_range(&br, -26 - (sps ? 6 * sps->bit_depth_luma_minus8 : 0), 25);
		pp.pic_init_qs_minus26 = se_range(&br, -26, 25);
		pp.chroma_qp_index_offset = se_range(&br, -12, 12);
		pp.deblocking_filter_control_present_flag = br_u1(&br);
		pp.constrained_intra_pred_flag = br_u1(&br);
		pp.redundant_pic_cnt_present_flag = br_u1(&br);
		pp.second_chroma_qp_index_offset = pp.chroma_qp_index_offset;

		if (br_more_rbsp_data(&br)) {
			pp.transform_8x8_mode_flag = br_u1(&br);
			pp.pic_scaling_matrix_present_flag = br_u1(&br);
			if (pp.pic_scaling_matrix_present_flag) {
				uint8_t cfi = sps ? sps->chroma_format_idc : 1;
				parse_scaling_lists(&br, pp.transform_8x8_mode_flag,
						    cfi, pp.scaling_list_4x4,
						    pp.scaling_list_8x8, sps);
			}
			pp.second_chroma_qp_index_offset = se_range(&br, -12, 12);
		}

		if (!br_finish_rbsp(&br))
			return -1;
		pp.valid = true;
		p->pps[pp.pic_parameter_set_id] = pp;
		return 0;
	}

	return -1;
}

int h264_parser_parse_avcc(struct h264_parser *p, const uint8_t *avcc,
			   unsigned int size)
{
	unsigned int pos = 5;
	unsigned int group, i;

	if (!avcc || size < 7 || avcc[0] != 1)
		return -1;

	for (group = 0; group < 2; group++) {
		unsigned int count, type = group ? H264_NAL_PPS : H264_NAL_SPS;

		if (pos == size)
			return -1;
		count = avcc[pos++] & (group ? 0xff : 0x1f);
		for (i = 0; i < count; i++) {
			struct nalu n;
			int rc;

			if (size - pos < 2)
				return -1;
			n.size = (avcc[pos] << 8) | avcc[pos + 1];
			pos += 2;
			n.data = avcc + pos;
			if (n.size > size - pos || nalu_h264_type(&n) != type)
				return -1;
			rc = h264_parser_parse_param_nal(p, &n);
			if (rc < 0)
				return rc;
			pos += n.size;
		}
	}

	if (pos != size) {
		unsigned int count;

		/* High-profile records can append chroma and depth fields plus SPS extensions. */
		if (size - pos < 4)
			return -1;
		pos += 3;
		count = avcc[pos++];
		for (i = 0; i < count; i++) {
			unsigned int length;

			if (size - pos < 2)
				return -1;
			length = (avcc[pos] << 8) | avcc[pos + 1];
			pos += 2;
			if (!length || length > size - pos ||
			    (avcc[pos] & 0x9f) != 13)
				return -1;
			pos += length;
		}
	}
	if (pos != size)
		return -1;
	return 0;
}

static void parse_one_rplm(struct bitreader *br, bool *flag,
			   struct h264_rplm *list, uint8_t *count, unsigned int max_pic_num)
{
	*flag = br_u1(br);
	if (!*flag)
		return;
	for (;;) {
		uint32_t idc;
		/* 码流耗尽时 br_ue_v 恒返回 0(永远不等于终止值 3), 会无限打转 ——
		 * 畸形切片头即可让解码线程永久占满 CPU。用 br_ue 的错误返回退出。 */
		if (!br_ue(br, &idc))
			break;
		if (idc == 3)
			break;
		if (*count >= 32 || idc > 2) {
			br->failed = true;
			break;
		}
		list[*count].idc = idc;
		list[*count].val = ue_max(br, idc == 2 ? 31 : max_pic_num - 1);
		(*count)++;
	}
}

static void parse_ref_pic_list_modification(struct bitreader *br,
					    struct h264_slice_hdr *h, unsigned int max_pic_num)
{
	uint8_t st = h->slice_type % 5;

	if (st != H264_SLICE_I && st != H264_SLICE_SI)
		parse_one_rplm(br, &h->ref_pic_list_modification_flag_l0,
			       h->rplm_l0, &h->n_rplm_l0, max_pic_num);
	if (st == H264_SLICE_B)
		parse_one_rplm(br, &h->ref_pic_list_modification_flag_l1,
			       h->rplm_l1, &h->n_rplm_l1, max_pic_num);
}

static void parse_pred_weight_table(struct bitreader *br,
				    struct h264_slice_hdr *h,
				    uint8_t chroma_array_type)
{
	uint8_t st = h->slice_type % 5;
	int num_l0 = h->num_ref_idx_l0_active_minus1 + 1;
	int num_l1 = h->num_ref_idx_l1_active_minus1 + 1;
	int list, i, j;

	h->luma_log2_weight_denom = ue_max(br, 7);
	if (chroma_array_type != 0)
		h->chroma_log2_weight_denom = ue_max(br, 7);
	h->has_pred_weights = true;

	for (list = 0; list < 2; list++) {
		int num = (list == 0) ? num_l0 : num_l1;
		struct v4l2_h264_weight_factors *wf = &h->weights[list];

		if (list == 1 && st != H264_SLICE_B)
			break;

		for (i = 0; i < num && i < 32; i++) {
			/* defaults */
			wf->luma_weight[i] = 1 << h->luma_log2_weight_denom;
			wf->luma_offset[i] = 0;
			for (j = 0; j < 2; j++) {
				wf->chroma_weight[i][j] =
					1 << h->chroma_log2_weight_denom;
				wf->chroma_offset[i][j] = 0;
			}

			if (br_u1(br)) {	/* luma_weight_lX_flag */
				wf->luma_weight[i] = se_range(br, -128, 127);
				wf->luma_offset[i] = se_range(br, -128, 127);
			}
			if (chroma_array_type != 0) {
				if (br_u1(br)) {	/* chroma_weight_lX_flag */
					for (j = 0; j < 2; j++) {
						wf->chroma_weight[i][j] = se_range(br, -128, 127);
						wf->chroma_offset[i][j] = se_range(br, -128, 127);
					}
				}
			}
		}
	}
}

static void parse_dec_ref_pic_marking(struct bitreader *br,
				      struct h264_slice_hdr *h, unsigned int max_pic_num)
{
	unsigned int start_pos = br_pos(br);
	unsigned int start_epb = br_epb_count(br);

	if (h->idr) {
		h->no_output_of_prior_pics_flag = br_u1(br);
		h->long_term_reference_flag = br_u1(br);
	} else {
		h->adaptive_ref_pic_marking_mode_flag = br_u1(br);
		if (h->adaptive_ref_pic_marking_mode_flag) {
			uint32_t op;
			do {
				uint32_t a1 = 0, a2 = 0;
				op = ue_max(br, 6);
				if (op && h->n_mmco == 32) {
					br->failed = true;
					break;
				}
				if (op == 1 || op == 3)
					a1 = ue_max(br, max_pic_num - 1);
				if (op == 2)
					a1 = ue_max(br, 31);
				if (op == 3 || op == 6)
					a2 = ue_max(br, 15);
				if (op == 4)
					a1 = ue_max(br, 16);
				if (op != 0 && h->n_mmco < 32) {
					h->mmco[h->n_mmco].op = op;
					h->mmco[h->n_mmco].arg1 = a1;
					h->mmco[h->n_mmco].arg2 = a2;
					h->n_mmco++;
				}
			} while (op != 0);
		}
	}

	h->dec_ref_pic_marking_bit_size =
		(br_pos(br) - start_pos) -
		8 * (br_epb_count(br) - start_epb);
}

int h264_parser_parse_slice(struct h264_parser *p, const struct nalu *n,
			    struct h264_slice_hdr *h)
{
	struct bitreader br;
	const struct h264_sps *sps;
	const struct h264_pps *pps;
	uint8_t chroma_array_type;
	unsigned int start_pos, start_epb;

	if (n->size < 2 || (n->data[0] & 0x80) ||
	    (nalu_h264_type(n) != H264_NAL_SLICE && nalu_h264_type(n) != H264_NAL_IDR))
		return -1;

	memset(h, 0, sizeof(*h));
	h->nal_ref_idc = (n->data[0] >> 5) & 0x3;
	h->nal_unit_type = n->data[0] & 0x1f;
	h->idr = (h->nal_unit_type == H264_NAL_IDR);

	br_init(&br, n->data + 1, n->size - 1);

	h->first_mb_in_slice = br_ue_v(&br);
	h->slice_type = ue_max(&br, 9);
	h->pic_parameter_set_id = ue_max(&br, 255);

	pps = h264_parser_get_pps(p, h->pic_parameter_set_id);
	if (!pps)
		return -1;
	sps = h264_parser_get_sps(p, pps->seq_parameter_set_id);
	if (!sps)
		return -1;
	chroma_array_type = sps->separate_colour_plane_flag ?
		0 : sps->chroma_format_idc;

	if (sps->separate_colour_plane_flag)
		h->colour_plane_id = br_u(&br, 2);

	h->frame_num = br_u(&br, sps->log2_max_frame_num_minus4 + 4);

	if (!sps->frame_mbs_only_flag) {
		h->field_pic_flag = br_u1(&br);
		if (h->field_pic_flag)
			h->bottom_field_flag = br_u1(&br);
	}

	if (h->idr)
		h->idr_pic_id = ue_max(&br, UINT16_MAX);

	start_pos = br_pos(&br);
	start_epb = br_epb_count(&br);

	if (sps->pic_order_cnt_type == 0) {
		h->pic_order_cnt_lsb =
			br_u(&br, sps->log2_max_pic_order_cnt_lsb_minus4 + 4);
		if (pps->bottom_field_pic_order_in_frame_present_flag &&
		    !h->field_pic_flag)
			h->delta_pic_order_cnt_bottom = br_se_v(&br);
	}
	if (sps->pic_order_cnt_type == 1 &&
	    !sps->delta_pic_order_always_zero_flag) {
		h->delta_pic_order_cnt[0] = br_se_v(&br);
		if (pps->bottom_field_pic_order_in_frame_present_flag &&
		    !h->field_pic_flag)
			h->delta_pic_order_cnt[1] = br_se_v(&br);
	}

	h->pic_order_cnt_bit_size =
		(br_pos(&br) - start_pos) - 8 * (br_epb_count(&br) - start_epb);

	if (pps->redundant_pic_cnt_present_flag)
		h->redundant_pic_cnt = br_ue_v(&br);

	if ((h->slice_type % 5) == H264_SLICE_B)
		h->direct_spatial_mv_pred_flag = br_u1(&br);

	h->num_ref_idx_l0_active_minus1 = pps->num_ref_idx_l0_default_active_minus1;
	h->num_ref_idx_l1_active_minus1 = pps->num_ref_idx_l1_default_active_minus1;
	{
		uint8_t st = h->slice_type % 5;
		if (st == H264_SLICE_P || st == H264_SLICE_SP ||
		    st == H264_SLICE_B) {
			h->num_ref_idx_active_override_flag = br_u1(&br);
			if (h->num_ref_idx_active_override_flag) {
				h->num_ref_idx_l0_active_minus1 = ue_max(&br, 31);
				if (st == H264_SLICE_B)
					h->num_ref_idx_l1_active_minus1 =
						ue_max(&br, 31);
			}
		}
	}

	unsigned int max_pic_num = 1u << (sps->log2_max_frame_num_minus4 + 4 + h->field_pic_flag);
	parse_ref_pic_list_modification(&br, h, max_pic_num);

	if ((pps->weighted_pred_flag &&
	     ((h->slice_type % 5) == H264_SLICE_P ||
	      (h->slice_type % 5) == H264_SLICE_SP)) ||
	    (pps->weighted_bipred_idc == 1 &&
	     (h->slice_type % 5) == H264_SLICE_B))
		parse_pred_weight_table(&br, h, chroma_array_type);

	if (h->nal_ref_idc != 0)
		parse_dec_ref_pic_marking(&br, h, max_pic_num);

	if (pps->entropy_coding_mode_flag &&
	    (h->slice_type % 5) != H264_SLICE_I &&
	    (h->slice_type % 5) != H264_SLICE_SI)
		h->cabac_init_idc = ue_max(&br, 2);

	h->slice_qp_delta = se_range(&br, -87, 87);
	int qp = 26 + pps->pic_init_qp_minus26 + h->slice_qp_delta;
	if (qp < -(6 * sps->bit_depth_luma_minus8) || qp > 51)
		return -1;

	if ((h->slice_type % 5) == H264_SLICE_SP ||
	    (h->slice_type % 5) == H264_SLICE_SI) {
		if ((h->slice_type % 5) == H264_SLICE_SP)
			h->sp_for_switch_flag = br_u1(&br);
		h->slice_qs_delta = br_se_v(&br);
	}

	if (pps->deblocking_filter_control_present_flag) {
		h->disable_deblocking_filter_idc = ue_max(&br, 2);
		if (h->disable_deblocking_filter_idc != 1) {
			h->slice_alpha_c0_offset_div2 = se_range(&br, -6, 6);
			h->slice_beta_offset_div2 = se_range(&br, -6, 6);
		}
	}

	/* num_slice_groups_minus1 > 0 map handling skipped (uncommon). */

	h->header_size = br_pos(&br);
	h->n_emulation_prevention_bytes = br_epb_count(&br);

	return br.failed || !br_remaining(&br) ? -1 : 0;
}

void h264_parser_compute_poc(struct h264_parser *p,
			     const struct h264_slice_hdr *h,
			     struct h264_poc *out)
{
	const struct h264_pps *pps = h264_parser_get_pps(p, h->pic_parameter_set_id);
	const struct h264_sps *sps = pps ? h264_parser_get_sps(p, pps->seq_parameter_set_id) : NULL;
	/* top/bottom 及各类型中间量用 int64: 三种 POC 类型都在 int32 上做加/乘,
	 * 畸形 SPS/slice 可致有符号溢出 UB。末尾写回 out 的 int32 字段是截断(非 UB)。 */
	int64_t top = 0, bottom = 0;

	memset(out, 0, sizeof(*out));
	if (!sps)
		return;

	if (sps->pic_order_cnt_type == 0) {
		int32_t max_poc_lsb =
			1 << (sps->log2_max_pic_order_cnt_lsb_minus4 + 4);
		int64_t prev_msb, prev_lsb, poc_msb;

		if (h->idr) {
			prev_msb = 0;
			prev_lsb = 0;
		} else {
			prev_msb = p->prev_poc_msb;
			prev_lsb = p->prev_poc_lsb;
		}

		if (h->pic_order_cnt_lsb < prev_lsb &&
		    (prev_lsb - h->pic_order_cnt_lsb) >= max_poc_lsb / 2)
			poc_msb = prev_msb + max_poc_lsb;
		else if (h->pic_order_cnt_lsb > prev_lsb &&
			 (h->pic_order_cnt_lsb - prev_lsb) > max_poc_lsb / 2)
			poc_msb = prev_msb - max_poc_lsb;
		else
			poc_msb = prev_msb;

		top = poc_msb + h->pic_order_cnt_lsb;
		bottom = top;
		if (!h->field_pic_flag)
			bottom = top + h->delta_pic_order_cnt_bottom;

		if (h->nal_ref_idc != 0) {
			p->prev_poc_msb = poc_msb;
			p->prev_poc_lsb = h->pic_order_cnt_lsb;
		}
	} else if (sps->pic_order_cnt_type == 1) {
		int32_t max_frame_num = 1 << (sps->log2_max_frame_num_minus4 + 4);
		/* 中间量用 int64: 畸形 SPS 的 offset_for_ref_frame 求和/cycle_cnt*delta
		 * 在 int32 上会有符号溢出 UB。源值均 <=32 位, 64 位算术不会溢出;
		 * POC 本是模运算, 末尾截回 int32 的 top/bottom 是实现定义截断, 非 UB。 */
		int64_t frame_num_offset, abs_frame_num, expected_poc;
		int64_t cycle_cnt = 0, frame_in_cycle = 0;
		int64_t expected_delta = 0;
		int i;

		if (h->idr)
			frame_num_offset = 0;
		else if (p->prev_frame_num > h->frame_num)
			frame_num_offset = p->prev_frame_num_offset + max_frame_num;
		else
			frame_num_offset = p->prev_frame_num_offset;

		for (i = 0; i < sps->num_ref_frames_in_pic_order_cnt_cycle; i++)
			expected_delta += sps->offset_for_ref_frame[i];

		if (sps->num_ref_frames_in_pic_order_cnt_cycle != 0)
			abs_frame_num = frame_num_offset + h->frame_num;
		else
			abs_frame_num = 0;
		if (h->nal_ref_idc == 0 && abs_frame_num > 0)
			abs_frame_num--;

		if (abs_frame_num > 0) {
			cycle_cnt = (abs_frame_num - 1) /
				sps->num_ref_frames_in_pic_order_cnt_cycle;
			frame_in_cycle = (abs_frame_num - 1) %
				sps->num_ref_frames_in_pic_order_cnt_cycle;
			expected_poc = cycle_cnt * expected_delta;
			for (i = 0; i <= frame_in_cycle; i++)
				expected_poc += sps->offset_for_ref_frame[i];
		} else {
			expected_poc = 0;
		}
		if (h->nal_ref_idc == 0)
			expected_poc += sps->offset_for_non_ref_pic;

		top = expected_poc + h->delta_pic_order_cnt[0];
		bottom = top + sps->offset_for_top_to_bottom_field +
			 h->delta_pic_order_cnt[1];

		p->prev_frame_num_offset = frame_num_offset;
		p->prev_frame_num = h->frame_num;
	} else { /* type 2 */
		int32_t max_frame_num = 1 << (sps->log2_max_frame_num_minus4 + 4);
		int64_t frame_num_offset, tmp_poc;

		if (h->idr)
			frame_num_offset = 0;
		else if (p->prev_frame_num > h->frame_num)
			frame_num_offset = p->prev_frame_num_offset + max_frame_num;
		else
			frame_num_offset = p->prev_frame_num_offset;

		if (h->idr)
			tmp_poc = 0;
		else if (h->nal_ref_idc == 0)
			tmp_poc = 2 * (frame_num_offset + h->frame_num) - 1;
		else
			tmp_poc = 2 * (frame_num_offset + h->frame_num);

		top = tmp_poc;
		bottom = tmp_poc;

		p->prev_frame_num_offset = frame_num_offset;
		p->prev_frame_num = h->frame_num;
	}

	out->top_field_order_cnt = top;
	out->bottom_field_order_cnt = bottom;
	out->poc = (top < bottom) ? top : bottom;
	if (h->field_pic_flag)
		out->poc = h->bottom_field_flag ? bottom : top;

	p->have_prev = true;
}
/*
 * 查出本 slice 用的参数集，其余交给平台实现——两版 uapi 的字段划分不同，
 * 见 h264_ctrls.h。
 */
int h264_parser_fill_controls(struct h264_parser *p,
			      const struct h264_slice_hdr *h,
			      const struct h264_poc *poc,
			      struct vdec_h264_ctrls *ctrl)
{
	const struct h264_pps *pps = h264_parser_get_pps(p, h->pic_parameter_set_id);
	const struct h264_sps *sps = pps ? h264_parser_get_sps(p, pps->seq_parameter_set_id) : NULL;

	if (!sps || !pps)
		return -1;

	h264_ctrls_fill(ctrl, sps, pps, h, poc);
	return 0;
}
