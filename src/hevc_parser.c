/*
 * H.265/HEVC 参数集 + slice segment header 解析。语法条款号按 ITU-T H.265。
 *
 * CTU 层交给硬件，参数集中的可选语法需走到 RBSP 结束位。
 */

#include <string.h>

#include "hevc_parser.h"
#include "bitreader.h"

#define HEVC_MAX_SUB_LAYERS	7

static void *hevc_memzero(void *p, unsigned int n)
{
	return memset(p, 0, n);
}

void hevc_parser_init(struct hevc_parser *p)
{
	hevc_memzero(p, sizeof(*p));
}

void hevc_parser_reset_poc(struct hevc_parser *p)
{
	p->prev_tid0_poc_lsb = 0;
	p->prev_tid0_poc_msb = 0;
	p->poc_seeded = false;
}

bool hevc_parser_has_vps(const struct hevc_parser *p, const struct hevc_sps *sps)
{
	return sps && sps->video_parameter_set_id < HEVC_MAX_VPS_COUNT &&
		sps->max_sub_layers_minus1 < p->vps_sub_layers[sps->video_parameter_set_id];
}

const struct hevc_sps *hevc_parser_get_sps(const struct hevc_parser *p, int id)
{
	if (id < 0 || id >= HEVC_MAX_SPS_COUNT || !p->sps[id].valid)
		return NULL;
	return &p->sps[id];
}

const struct hevc_pps *hevc_parser_get_pps(const struct hevc_parser *p, int id)
{
	if (id < 0 || id >= HEVC_MAX_PPS_COUNT || !p->pps[id].valid)
		return NULL;
	return &p->pps[id];
}

const struct hevc_sps *hevc_parser_sps_for_slice(const struct hevc_parser *p,
						 const struct hevc_slice_hdr *h)
{
	const struct hevc_pps *pps = hevc_parser_get_pps(p, h->pic_parameter_set_id);

	return pps ? hevc_parser_get_sps(p, pps->seq_parameter_set_id) : NULL;
}

void hevc_sps_crop(const struct hevc_sps *sps, unsigned int *w, unsigned int *h)
{
	/* 7.4.3.2.1: SubWidthC/SubHeightC 由 chroma_format_idc 决定 */
	unsigned int sub_w = 1, sub_h = 1;
	unsigned int cw = sps->pic_width_in_luma_samples;
	unsigned int ch = sps->pic_height_in_luma_samples;

	if (sps->chroma_format_idc == 1) {		/* 4:2:0 */
		sub_w = 2; sub_h = 2;
	} else if (sps->chroma_format_idc == 2) {	/* 4:2:2 */
		sub_w = 2; sub_h = 1;
	}

	if (sps->conformance_window_flag) {
		unsigned int dx = sub_w * (sps->conf_win_left_offset +
					   sps->conf_win_right_offset);
		unsigned int dy = sub_h * (sps->conf_win_top_offset +
					   sps->conf_win_bottom_offset);
		if (dx < cw)
			cw -= dx;
		if (dy < ch)
			ch -= dy;
	}
	*w = cw;
	*h = ch;
}

/* ---- 7.3.3 profile_tier_level ---- */

static int parse_profile_tier_level(struct bitreader *br, unsigned int max_sub_layers_minus1)
{
	bool sub_profile[HEVC_MAX_SUB_LAYERS], sub_level[HEVC_MAX_SUB_LAYERS];
	unsigned int i;

	unsigned int space = br_u(br, 2);
	br_u1(br);
	unsigned int profile = br_u(br, 5);
	uint32_t compatibility = br_u(br, 32);
	if (br->failed)
		return -1;
	/* Main、Main 10 的 8-bit 子集和 Main Still Picture 共享基础语法。 */
	if (space || (!(profile >= 1 && profile <= 3) && !(compatibility & 0x70000000)))
		return SRGNVDEC_PARSE_UNSUPPORTED;
	if (!br_skip(br, 48))
		return -1;
	if (!br_skip(br, 8))		/* general_level_idc */
		return -1;

	if (max_sub_layers_minus1 > HEVC_MAX_SUB_LAYERS - 1)
		return -1;
	for (i = 0; i < max_sub_layers_minus1; i++) {
		sub_profile[i] = br_u1(br);
		sub_level[i] = br_u1(br);
	}
	/* 子层数不足 8 时补齐到 8 个 2 bit 保留位 */
	if (max_sub_layers_minus1 > 0 &&
	    !br_skip(br, 2 * (8 - max_sub_layers_minus1)))
		return -1;

	for (i = 0; i < max_sub_layers_minus1; i++) {
		if (sub_profile[i] && !br_skip(br, 2 + 1 + 5 + 32 + 4 + 43 + 1))
			return -1;
		if (sub_level[i] && !br_skip(br, 8))
			return -1;
	}
	return br->failed ? -1 : 0;
}

/* ---- 7.3.4 scaling_list_data：不取值，但必须精确走完 ---- */

static bool skip_scaling_list_data(struct bitreader *br)
{
	unsigned int size_id, matrix_id, i;

	for (size_id = 0; size_id < 4; size_id++) {
		for (matrix_id = 0; matrix_id < 6;
		     matrix_id += (size_id == 3) ? 3 : 1) {
			if (!br_u1(br)) {
				uint32_t delta;

				if (!br_ue(br, &delta))	/* pred_matrix_id_delta */
					return false;
			} else {
				unsigned int coef_num =
					1u << (4 + (size_id << 1));
				int32_t v;

				if (coef_num > 64)
					coef_num = 64;
				if (size_id > 1 && !br_se(br, &v))
					return false;	/* dc_coef_minus8 */
				for (i = 0; i < coef_num; i++)
					if (!br_se(br, &v))
						return false;
			}
		}
	}
	return true;
}

/* ---- 7.3.7 short_term_ref_pic_set ---- */

/*
 * 解析第 idx 组 RPS 写进 *out。sets/num_sets 是已解析出来的前若干组，
 * 供 inter_ref_pic_set_prediction 引用(slice 里现写的那组 idx ==
 * num_short_term_ref_pic_sets)。
 */
static bool parse_st_rps(struct bitreader *br, unsigned int idx,
			 const struct hevc_st_rps *sets, unsigned int num_sets,
			 struct hevc_st_rps *out,
			 uint8_t *num_delta_pocs_of_ref_rps_idx)
{
	bool inter_pred = false;
	uint32_t v;

	hevc_memzero(out, sizeof(*out));
	if (num_delta_pocs_of_ref_rps_idx)
		*num_delta_pocs_of_ref_rps_idx = 0;

	if (idx != 0)
		inter_pred = br_u1(br);

	if (inter_pred) {
		/* 照抄前面某一组再逐项增删 (7.4.8) */
		const struct hevc_st_rps *ref;
		uint32_t delta_idx_minus1 = 0;
		int32_t delta_rps;
		unsigned int ref_idx, num_delta, j, i;
		bool used[HEVC_MAX_REFS * 2 + 1];
		bool use_delta[HEVC_MAX_REFS * 2 + 1];

		if (idx == num_sets && !br_ue(br, &delta_idx_minus1))
			return false;
		if (delta_idx_minus1 + 1 > idx)
			return false;
		ref_idx = idx - (delta_idx_minus1 + 1);
		if (ref_idx >= num_sets)
			return false;
		ref = &sets[ref_idx];

		{
			uint32_t sign = br_u1(br);
			uint32_t abs_minus1;

			if (!br_ue(br, &abs_minus1))
				return false;
			if (abs_minus1 > 0x7fff)
				return false;
			delta_rps = (int32_t)(1 - 2 * (int32_t)sign) *
				    (int32_t)(abs_minus1 + 1);
		}

		num_delta = hevc_st_rps_num_delta_pocs(ref);
		if (num_delta > HEVC_MAX_REFS * 2)
			return false;
		if (num_delta_pocs_of_ref_rps_idx)
			*num_delta_pocs_of_ref_rps_idx = (uint8_t)num_delta;

		for (j = 0; j <= num_delta; j++) {
			used[j] = br_u1(br);
			use_delta[j] = used[j] ? true : (bool)br_u1(br);
		}

		/*
		 * S0(负向)：先扫参考集的正向项(倒序)，再是 deltaRps 本身，
		 * 最后是参考集的负向项 —— 顺序不能换，出来的必须是递减序列。
		 */
		i = 0;
		for (j = ref->num_positive_pics; j-- > 0;) {
			int32_t dpoc = ref->delta_poc_s1[j] + delta_rps;

			if (dpoc < 0 && use_delta[ref->num_negative_pics + j]) {
				if (i >= HEVC_MAX_REFS)
					return false;
				out->delta_poc_s0[i] = dpoc;
				out->used_by_curr_pic_s0[i++] =
					used[ref->num_negative_pics + j];
			}
		}
		if (delta_rps < 0 && use_delta[num_delta]) {
			if (i >= HEVC_MAX_REFS)
				return false;
			out->delta_poc_s0[i] = delta_rps;
			out->used_by_curr_pic_s0[i++] = used[num_delta];
		}
		for (j = 0; j < ref->num_negative_pics; j++) {
			int32_t dpoc = ref->delta_poc_s0[j] + delta_rps;

			if (dpoc < 0 && use_delta[j]) {
				if (i >= HEVC_MAX_REFS)
					return false;
				out->delta_poc_s0[i] = dpoc;
				out->used_by_curr_pic_s0[i++] = used[j];
			}
		}
		out->num_negative_pics = (uint8_t)i;

		/* S1(正向)：与上面镜像对称 */
		i = 0;
		for (j = ref->num_negative_pics; j-- > 0;) {
			int32_t dpoc = ref->delta_poc_s0[j] + delta_rps;

			if (dpoc > 0 && use_delta[j]) {
				if (i >= HEVC_MAX_REFS)
					return false;
				out->delta_poc_s1[i] = dpoc;
				out->used_by_curr_pic_s1[i++] = used[j];
			}
		}
		if (delta_rps > 0 && use_delta[num_delta]) {
			if (i >= HEVC_MAX_REFS)
				return false;
			out->delta_poc_s1[i] = delta_rps;
			out->used_by_curr_pic_s1[i++] = used[num_delta];
		}
		for (j = 0; j < ref->num_positive_pics; j++) {
			int32_t dpoc = ref->delta_poc_s1[j] + delta_rps;

			if (dpoc > 0 && use_delta[ref->num_negative_pics + j]) {
				if (i >= HEVC_MAX_REFS)
					return false;
				out->delta_poc_s1[i] = dpoc;
				out->used_by_curr_pic_s1[i++] =
					used[ref->num_negative_pics + j];
			}
		}
		out->num_positive_pics = (uint8_t)i;
		return true;
	}

	/* 显式写法：两串递增的 delta_poc_minus1 */
	if (!br_ue(br, &v) || v > HEVC_MAX_REFS)
		return false;
	out->num_negative_pics = (uint8_t)v;
	if (!br_ue(br, &v) || v > HEVC_MAX_REFS)
		return false;
	out->num_positive_pics = (uint8_t)v;

	{
		int32_t prev = 0;
		unsigned int i;

		for (i = 0; i < out->num_negative_pics; i++) {
			uint32_t d;

			if (!br_ue(br, &d) || d > 0x7fff)
				return false;
			prev -= (int32_t)(d + 1);
			out->delta_poc_s0[i] = prev;
			out->used_by_curr_pic_s0[i] = br_u1(br);
		}
		prev = 0;
		for (i = 0; i < out->num_positive_pics; i++) {
			uint32_t d;

			if (!br_ue(br, &d) || d > 0x7fff)
				return false;
			prev += (int32_t)(d + 1);
			out->delta_poc_s1[i] = prev;
			out->used_by_curr_pic_s1[i] = br_u1(br);
		}
	}
	return br_remaining(br) > 0;
}

/* ---- 7.3.2.2 SPS ---- */

static bool skip_hrd(struct bitreader *br, unsigned int last_layer)
{
	unsigned int nal = br_u1(br), vcl = br_u1(br);
	bool sub_pic = false;
	if (nal || vcl) {
		sub_pic = br_u1(br);
		if (sub_pic)
			br_skip(br, 19);
		br_skip(br, 8 + (sub_pic ? 4 : 0) + 15);
	}
	for (unsigned int i = 0; i <= last_layer; i++) {
		bool fixed_rate = br_u1(br);
		bool low_delay = false;
		if (!fixed_rate)
			fixed_rate = br_u1(br);
		if (fixed_rate) {
			if (br_ue_v(br) > 2047)
				return false;
		} else {
			low_delay = br_u1(br);
		}
		unsigned int last_cpb = low_delay ? 0 : br_ue_v(br);
		if (br->failed || last_cpb > 31)
			return false;
		for (unsigned int kind = 0; kind < nal + vcl; kind++) {
			for (unsigned int j = 0; j <= last_cpb; j++) {
				br_ue_v(br);
				br_ue_v(br);
				if (sub_pic) {
					br_ue_v(br);
					br_ue_v(br);
				}
				br_u1(br);
			}
		}
	}
	return !br->failed;
}

static bool skip_timing(struct bitreader *br)
{
	if (!br_u(br, 32) || !br_u(br, 32))
		return false;
	if (br_u1(br))
		br_ue_v(br);
	return !br->failed;
}

static int parse_vui(struct bitreader *br, unsigned int last_layer)
{
	if (br_u1(br) && br_u(br, 8) == 255)
		br_skip(br, 32);
	if (br_u1(br))
		br_u1(br);
	if (br_u1(br)) {
		br_skip(br, 4);
		if (br_u1(br))
			br_skip(br, 24);
	}
	if (br_u1(br)) {
		if (br_ue_v(br) > 5 || br_ue_v(br) > 5)
			return -1;
	}
	br_u1(br);
	if (br_u1(br)) /* field_seq_flag */
		return SRGNVDEC_PARSE_UNSUPPORTED;
	br_u1(br);
	if (br_u1(br))
		for (unsigned int i = 0; i < 4; i++)
			br_ue_v(br);
	if (br_u1(br)) {
		if (!skip_timing(br) || (br_u1(br) && !skip_hrd(br, last_layer)))
			return -1;
	}
	if (br_u1(br)) {
		br_skip(br, 3);
		if (br_ue_v(br) > 4095)
			return -1;
		for (unsigned int i = 0; i < 4; i++)
			if (br_ue_v(br) > 16)
				return -1;
	}
	return br->failed ? -1 : 0;
}

static int finish_parameter_set(struct bitreader *br)
{
	if (br_u1(br) && br_u(br, 8))
		return SRGNVDEC_PARSE_UNSUPPORTED;
	return br_finish_rbsp(br) ? 0 : -1;
}

static int parse_vps(struct hevc_parser *p, struct bitreader *br)
{
	unsigned int id = br_u(br, 4);
	if (br_u(br, 2) != 3)
		return br->failed ? -1 : SRGNVDEC_PARSE_UNSUPPORTED;
	if (br_u(br, 6)) /* 单层解码无 inter-layer reference */
		return SRGNVDEC_PARSE_UNSUPPORTED;
	unsigned int last = br_u(br, 3);
	bool nested = br_u1(br);
	if (last > 6 || (!last && !nested) || br_u(br, 16) != 0xffff)
		return -1;
	int rc = parse_profile_tier_level(br, last);
	if (rc < 0)
		return rc;
	for (unsigned int i = br_u1(br) ? 0 : last; i <= last; i++) {
		unsigned int dpb_minus1 = br_ue_v(br);
		if (dpb_minus1 > 15 || br_ue_v(br) > dpb_minus1)
			return -1;
		br_ue_v(br);
	}
	if (br_u(br, 6) || br_ue_v(br))
		return SRGNVDEC_PARSE_UNSUPPORTED;
	if (br_u1(br)) {
		if (!skip_timing(br))
			return -1;
		unsigned int hrd_count = br_ue_v(br);
		if (hrd_count > 1 || (hrd_count && (br_ue_v(br) || !skip_hrd(br, last))))
			return -1;
	}
	if (br_u1(br))
		return SRGNVDEC_PARSE_UNSUPPORTED;
	if (!br_finish_rbsp(br))
		return -1;
	p->vps_sub_layers[id] = last + 1;
	return 0;
}

static int parse_sps(struct hevc_parser *p, struct bitreader *br)
{
	struct hevc_sps s;
	uint32_t v;
	unsigned int i;

	hevc_memzero(&s, sizeof(s));

	s.video_parameter_set_id = br_u(br, 4);
	s.max_sub_layers_minus1 = br_u(br, 3);
	bool nested = br_u1(br);
	if (s.max_sub_layers_minus1 > 6 || (!s.max_sub_layers_minus1 && !nested))
		return -1;

	int rc = parse_profile_tier_level(br, s.max_sub_layers_minus1);
	if (rc < 0)
		return rc;

	if (!br_ue(br, &v) || v >= HEVC_MAX_SPS_COUNT)
		return -1;
	s.seq_parameter_set_id = (uint8_t)v;

	if (!br_ue(br, &v) || v > 3)
		return -1;
	s.chroma_format_idc = (uint8_t)v;
	if (s.chroma_format_idc == 3)
		s.separate_colour_plane_flag = br_u1(br);

	if (!br_ue(br, &v) || v == 0 || v > 16384)
		return -1;
	s.pic_width_in_luma_samples = (uint16_t)v;
	if (!br_ue(br, &v) || v == 0 || v > 16384)
		return -1;
	s.pic_height_in_luma_samples = (uint16_t)v;

	s.conformance_window_flag = br_u1(br);
	if (s.conformance_window_flag) {
		if (!br_ue(br, &s.conf_win_left_offset) ||
		    !br_ue(br, &s.conf_win_right_offset) ||
		    !br_ue(br, &s.conf_win_top_offset) ||
		    !br_ue(br, &s.conf_win_bottom_offset))
			return -1;
		/* 钳制：畸形值会让 hevc_sps_crop 算出荒唐尺寸 */
		if (s.conf_win_left_offset > 16384 ||
		    s.conf_win_right_offset > 16384 ||
		    s.conf_win_top_offset > 16384 ||
		    s.conf_win_bottom_offset > 16384)
			return -1;
	}

	if (!br_ue(br, &v) || v > 8)
		return -1;
	s.bit_depth_luma_minus8 = (uint8_t)v;
	if (!br_ue(br, &v) || v > 8)
		return -1;
	s.bit_depth_chroma_minus8 = (uint8_t)v;
	if (!br_ue(br, &v) || v > 12)		/* 上限见 7.4.3.2.1 */
		return -1;
	s.log2_max_pic_order_cnt_lsb_minus4 = (uint8_t)v;

	{
		bool sub_layer_ordering_info = br_u1(br);
		unsigned int start = sub_layer_ordering_info ?
			0 : s.max_sub_layers_minus1;

		for (i = start; i <= s.max_sub_layers_minus1; i++) {
			uint32_t a, b, c;

			if (!br_ue(br, &a) || !br_ue(br, &b) || !br_ue(br, &c))
				return -1;
			/* 只留最高子层那组，那才是整条流的账 */
			if (a > 15 || b > a)
				return -1;
			s.max_dec_pic_buffering_minus1 = (uint8_t)a;
			s.max_num_reorder_pics = (uint8_t)b;
			s.max_latency_increase_plus1 = (uint8_t)(c > 255 ? 255 : c);
		}
	}

	if (!br_ue(br, &v) || v > 3)
		return -1;
	s.log2_min_luma_coding_block_size_minus3 = (uint8_t)v;
	if (!br_ue(br, &v) || v > 3)
		return -1;
	s.log2_diff_max_min_luma_coding_block_size = (uint8_t)v;
	if (!br_ue(br, &v) || v > 3)
		return -1;
	s.log2_min_luma_transform_block_size_minus2 = (uint8_t)v;
	if (!br_ue(br, &v) || v > 3)
		return -1;
	s.log2_diff_max_min_luma_transform_block_size = (uint8_t)v;
	if (!br_ue(br, &v) || v > 4)
		return -1;
	s.max_transform_hierarchy_depth_inter = (uint8_t)v;
	if (!br_ue(br, &v) || v > 4)
		return -1;
	s.max_transform_hierarchy_depth_intra = (uint8_t)v;

	s.scaling_list_enabled_flag = br_u1(br);
	if (s.scaling_list_enabled_flag) {
		s.sps_scaling_list_data_present_flag = br_u1(br);
		if (s.sps_scaling_list_data_present_flag &&
		    !skip_scaling_list_data(br))
			return -1;
	}

	s.amp_enabled_flag = br_u1(br);
	s.sample_adaptive_offset_enabled_flag = br_u1(br);
	s.pcm_enabled_flag = br_u1(br);
	if (s.pcm_enabled_flag) {
		s.pcm_sample_bit_depth_luma_minus1 = br_u(br, 4);
		s.pcm_sample_bit_depth_chroma_minus1 = br_u(br, 4);
		if (!br_ue(br, &v) || v > 3)
			return -1;
		s.log2_min_pcm_luma_coding_block_size_minus3 = (uint8_t)v;
		if (!br_ue(br, &v) || v > 3)
			return -1;
		s.log2_diff_max_min_pcm_luma_coding_block_size = (uint8_t)v;
		s.pcm_loop_filter_disabled_flag = br_u1(br);
	}

	if (!br_ue(br, &v) || v > 64)
		return -1;
	s.num_short_term_ref_pic_sets = (uint8_t)v;
	for (i = 0; i < s.num_short_term_ref_pic_sets; i++)
		if (!parse_st_rps(br, i, s.st_rps, i, &s.st_rps[i], NULL))
			return -1;

	s.long_term_ref_pics_present_flag = br_u1(br);
	if (s.long_term_ref_pics_present_flag) {
		if (!br_ue(br, &v) || v > 32)
			return -1;
		s.num_long_term_ref_pics_sps = (uint8_t)v;
		for (i = 0; i < s.num_long_term_ref_pics_sps; i++) {
			s.lt_ref_pic_poc_lsb_sps[i] = (uint16_t)br_u(br,
				s.log2_max_pic_order_cnt_lsb_minus4 + 4);
			s.used_by_curr_pic_lt_sps_flag[i] = br_u1(br);
		}
	}

	s.temporal_mvp_enabled_flag = br_u1(br);
	s.strong_intra_smoothing_enabled_flag = br_u1(br);
	if (br_u1(br)) {
		rc = parse_vui(br, s.max_sub_layers_minus1);
		if (rc < 0)
			return rc;
	}
	rc = finish_parameter_set(br);
	if (rc < 0)
		return rc;

	/* 派生量 (7.4.3.2.1) */
	s.ctb_log2_size_y = (uint8_t)(s.log2_min_luma_coding_block_size_minus3 + 3 +
				      s.log2_diff_max_min_luma_coding_block_size);
	if (s.ctb_log2_size_y < 4 || s.ctb_log2_size_y > 6)
		return -1;
	{
		unsigned int ctb = 1u << s.ctb_log2_size_y;

		s.pic_width_in_ctbs_y =
			(s.pic_width_in_luma_samples + ctb - 1) / ctb;
		s.pic_height_in_ctbs_y =
			(s.pic_height_in_luma_samples + ctb - 1) / ctb;
		s.pic_size_in_ctbs_y = s.pic_width_in_ctbs_y *
				       s.pic_height_in_ctbs_y;
	}

	s.valid = true;
	p->sps[s.seq_parameter_set_id] = s;
	return 0;
}

/* ---- 7.3.2.3 PPS ---- */

static int parse_pps(struct hevc_parser *p, struct bitreader *br)
{
	struct hevc_pps q;
	uint32_t v;
	int32_t sv;
	unsigned int i;

	hevc_memzero(&q, sizeof(q));

	if (!br_ue(br, &v) || v >= HEVC_MAX_PPS_COUNT)
		return -1;
	q.pic_parameter_set_id = (uint8_t)v;
	if (!br_ue(br, &v) || v >= HEVC_MAX_SPS_COUNT)
		return -1;
	q.seq_parameter_set_id = (uint8_t)v;

	q.dependent_slice_segments_enabled_flag = br_u1(br);
	q.output_flag_present_flag = br_u1(br);
	q.num_extra_slice_header_bits = br_u(br, 3);
	q.sign_data_hiding_enabled_flag = br_u1(br);
	q.cabac_init_present_flag = br_u1(br);

	if (!br_ue(br, &v) || v > 14)
		return -1;
	q.num_ref_idx_l0_default_active_minus1 = (uint8_t)v;
	if (!br_ue(br, &v) || v > 14)
		return -1;
	q.num_ref_idx_l1_default_active_minus1 = (uint8_t)v;

	if (!br_se(br, &sv) || sv < -62 || sv > 25)
		return -1;
	q.init_qp_minus26 = (int8_t)sv;

	q.constrained_intra_pred_flag = br_u1(br);
	q.transform_skip_enabled_flag = br_u1(br);
	q.cu_qp_delta_enabled_flag = br_u1(br);
	if (q.cu_qp_delta_enabled_flag) {
		if (!br_ue(br, &v) || v > 3)
			return -1;
		q.diff_cu_qp_delta_depth = (uint8_t)v;
	}
	if (!br_se(br, &sv) || sv < -12 || sv > 12)
		return -1;
	q.cb_qp_offset = (int8_t)sv;
	if (!br_se(br, &sv) || sv < -12 || sv > 12)
		return -1;
	q.cr_qp_offset = (int8_t)sv;

	q.slice_chroma_qp_offsets_present_flag = br_u1(br);
	q.weighted_pred_flag = br_u1(br);
	q.weighted_bipred_flag = br_u1(br);
	q.transquant_bypass_enabled_flag = br_u1(br);
	q.tiles_enabled_flag = br_u1(br);
	q.entropy_coding_sync_enabled_flag = br_u1(br);

	if (q.tiles_enabled_flag) {
		if (!br_ue(br, &v) || v >= HEVC_MAX_TILE_COLUMNS)
			return -1;
		q.num_tile_columns_minus1 = (uint8_t)v;
		if (!br_ue(br, &v) || v >= HEVC_MAX_TILE_ROWS)
			return -1;
		q.num_tile_rows_minus1 = (uint8_t)v;
		q.uniform_spacing_flag = br_u1(br);
		if (!q.uniform_spacing_flag) {
			for (i = 0; i < q.num_tile_columns_minus1; i++) {
				if (!br_ue(br, &v) || v > 255)
					return -1;
				q.column_width_minus1[i] = (uint8_t)v;
			}
			for (i = 0; i < q.num_tile_rows_minus1; i++) {
				if (!br_ue(br, &v) || v > 255)
					return -1;
				q.row_height_minus1[i] = (uint8_t)v;
			}
		}
		q.loop_filter_across_tiles_enabled_flag = br_u1(br);
	} else {
		q.loop_filter_across_tiles_enabled_flag = true;
	}

	q.pps_loop_filter_across_slices_enabled_flag = br_u1(br);
	q.deblocking_filter_control_present_flag = br_u1(br);
	if (q.deblocking_filter_control_present_flag) {
		q.deblocking_filter_override_enabled_flag = br_u1(br);
		q.pps_deblocking_filter_disabled_flag = br_u1(br);
		if (!q.pps_deblocking_filter_disabled_flag) {
			if (!br_se(br, &sv) || sv < -6 || sv > 6)
				return -1;
			q.pps_beta_offset_div2 = (int8_t)sv;
			if (!br_se(br, &sv) || sv < -6 || sv > 6)
				return -1;
			q.pps_tc_offset_div2 = (int8_t)sv;
		}
	}

	q.pps_scaling_list_data_present_flag = br_u1(br);
	if (q.pps_scaling_list_data_present_flag && !skip_scaling_list_data(br))
		return -1;

	q.lists_modification_present_flag = br_u1(br);
	if (!br_ue(br, &v) || v > 4)
		return -1;
	q.log2_parallel_merge_level_minus2 = (uint8_t)v;
	q.slice_segment_header_extension_present_flag = br_u1(br);
	int rc = finish_parameter_set(br);
	if (rc < 0)
		return rc;

	q.valid = true;
	p->pps[q.pic_parameter_set_id] = q;
	return 0;
}

int hevc_parser_parse_param_nal(struct hevc_parser *p, const struct nalu *n)
{
	struct bitreader br;
	unsigned int type = nalu_h265_type(n);
	int rc = hevc_check_nal_header(n);

	if (rc < 0)
		return rc;
	if (n->size < 3)
		return -1;

	/* 跳过 2 字节 NAL 头 */
	br_init(&br, n->data + 2, n->size - 2);

	switch (type) {
	case HEVC_NAL_SPS:
		return parse_sps(p, &br);
	case HEVC_NAL_PPS:
		return parse_pps(p, &br);
	case HEVC_NAL_VPS:
		return parse_vps(p, &br);
	default:
		return -1;
	}
}

/* ---- ISO/IEC 14496-15 HEVCDecoderConfigurationRecord ---- */

int hevc_parser_parse_hvcc(struct hevc_parser *p, const uint8_t *data,
			   unsigned int size)
{
	unsigned int pos, num_arrays, i;

	/* 固定头 22 字节，第 22 字节是 numOfArrays */
	if (!data || size < 23)
		return -1;
	if (data[0] != 1)		/* configurationVersion */
		return -1;

	num_arrays = data[22];
	pos = 23;

	for (i = 0; i < num_arrays; i++) {
		unsigned int type, num_nalus, j;

		/* array_completeness(1) reserved(1) NAL_unit_type(6) | numNalus(16) */
		if (size - pos < 3)
			return -1;
		type = data[pos] & 0x3f;
		num_nalus = ((unsigned int)data[pos + 1] << 8) | data[pos + 2];
		pos += 3;

		for (j = 0; j < num_nalus; j++) {
			unsigned int nal_size;
			struct nalu nal;
			int rc;

			if (size - pos < 2)
				return -1;
			nal_size = ((unsigned int)data[pos] << 8) | data[pos + 1];
			pos += 2;
			if (nal_size > size - pos)
				return -1;

			nal.data = data + pos;
			nal.size = nal_size;
			rc = hevc_check_nal_header(&nal);
			if (rc < 0)
				return rc;
			if (nalu_h265_type(&nal) != type)
				return -1;
			if (type == HEVC_NAL_VPS || type == HEVC_NAL_SPS ||
			    type == HEVC_NAL_PPS) {
				rc = hevc_parser_parse_param_nal(p, &nal);
				if (rc < 0)
					return rc;
			}
			pos += nal_size;
		}
	}
	return pos == size ? 0 : -1;
}

/* ---- 7.3.6 slice segment header ---- */

int hevc_parser_parse_slice(struct hevc_parser *p, const struct nalu *n,
			    struct hevc_slice_hdr *out)
{
	struct bitreader br;
	const struct hevc_pps *pps;
	const struct hevc_sps *sps;
	struct hevc_slice_hdr h;
	uint32_t v;
	int32_t sv;
	unsigned int i;
	int rc = hevc_check_nal_header(n);

	if (rc < 0)
		return rc;

	hevc_memzero(&h, sizeof(h));
	h.nal_unit_type = (uint8_t)nalu_h265_type(n);
	h.nuh_temporal_id_plus1 = (uint8_t)(n->data[1] & 0x07);
	if (!hevc_nal_is_vcl(h.nal_unit_type))
		return -1;

	br_init(&br, n->data + 2, n->size - 2);

	h.first_slice_segment_in_pic_flag = br_u1(&br);
	if (hevc_nal_is_irap(h.nal_unit_type))
		h.no_output_of_prior_pics_flag = br_u1(&br);

	if (!br_ue(&br, &v) || v >= HEVC_MAX_PPS_COUNT)
		return -1;
	h.pic_parameter_set_id = (uint8_t)v;

	pps = hevc_parser_get_pps(p, h.pic_parameter_set_id);
	if (!pps)
		return -1;
	sps = hevc_parser_get_sps(p, pps->seq_parameter_set_id);
	if (!hevc_parser_has_vps(p, sps))
		return -1;

	if (!h.first_slice_segment_in_pic_flag) {
		unsigned int bits = 0, n_ctbs = sps->pic_size_in_ctbs_y;

		if (pps->dependent_slice_segments_enabled_flag)
			h.dependent_slice_segment_flag = br_u1(&br);
		/* slice_segment_address 是 Ceil(Log2(PicSizeInCtbsY)) 位 */
		while ((1u << bits) < n_ctbs)
			bits++;
		h.slice_segment_addr = br_u(&br, bits);
	}

	if (h.dependent_slice_segment_flag) {
		/*
		 * 依赖 slice segment 的头到此为止，其余字段沿用同帧首个独立
		 * segment 的值。本栈是单 slice/帧契约，走到这里说明遇上了多
		 * slice 流 —— 交给调用方拒绝，别装作解出来了。
		 */
		h.header_bit_size = br_pos(&br) + 16;
		h.n_emulation_prevention_bytes = br_epb_count(&br);
		if (br.failed)
			return -1;
		*out = h;
		return 0;
	}

	if (pps->num_extra_slice_header_bits &&
	    !br_skip(&br, pps->num_extra_slice_header_bits))
		return -1;

	if (!br_ue(&br, &v) || v > 2)
		return -1;
	h.slice_type = (uint8_t)v;

	if (pps->output_flag_present_flag)
		h.pic_output_flag = br_u1(&br);
	else
		h.pic_output_flag = true;

	if (sps->separate_colour_plane_flag)
		h.colour_plane_id = br_u(&br, 2);

	if (!hevc_nal_is_idr(h.nal_unit_type)) {
		unsigned int poc_bits = sps->log2_max_pic_order_cnt_lsb_minus4 + 4;

		h.pic_order_cnt_lsb = (uint16_t)br_u(&br, poc_bits);

		h.short_term_ref_pic_set_sps_flag = br_u1(&br);
		if (!h.short_term_ref_pic_set_sps_flag) {
			unsigned int before = br_pos(&br);

			if (!parse_st_rps(&br, sps->num_short_term_ref_pic_sets,
					  sps->st_rps,
					  sps->num_short_term_ref_pic_sets,
					  &h.rps,
					  &h.num_delta_pocs_of_ref_rps_idx))
				return -1;
			h.short_term_ref_pic_set_size =
				(uint16_t)(br_pos(&br) - before);
		} else if (sps->num_short_term_ref_pic_sets > 1) {
			unsigned int bits = 0;

			while ((1u << bits) < sps->num_short_term_ref_pic_sets)
				bits++;
			h.short_term_ref_pic_set_idx = (uint8_t)br_u(&br, bits);
			if (h.short_term_ref_pic_set_idx >=
			    sps->num_short_term_ref_pic_sets)
				return -1;
			h.rps = sps->st_rps[h.short_term_ref_pic_set_idx];
		} else if (sps->num_short_term_ref_pic_sets == 1) {
			h.rps = sps->st_rps[0];
		}

		if (sps->long_term_ref_pics_present_flag) {
			unsigned int poc_lsb_bits =
				sps->log2_max_pic_order_cnt_lsb_minus4 + 4;
			unsigned int before = br_pos(&br);
			uint32_t prev_msb_cycle = 0;

			if (sps->num_long_term_ref_pics_sps > 0) {
				if (!br_ue(&br, &v) ||
				    v > sps->num_long_term_ref_pics_sps)
					return -1;
				h.num_long_term_sps = (uint8_t)v;
			}
			if (!br_ue(&br, &v) || v > HEVC_MAX_REFS)
				return -1;
			h.num_long_term_pics = (uint8_t)v;
			if ((unsigned int)h.num_long_term_sps +
			    h.num_long_term_pics > HEVC_MAX_REFS)
				return -1;

			for (i = 0; i < (unsigned int)h.num_long_term_sps +
					h.num_long_term_pics; i++) {
				if (i < h.num_long_term_sps) {
					unsigned int idx = 0;

					if (sps->num_long_term_ref_pics_sps > 1) {
						unsigned int bits = 0;

						while ((1u << bits) <
						       sps->num_long_term_ref_pics_sps)
							bits++;
						idx = br_u(&br, bits);
					}
					if (idx >= sps->num_long_term_ref_pics_sps)
						return -1;
					h.lt_poc_lsb[i] =
						sps->lt_ref_pic_poc_lsb_sps[idx];
					h.lt_used_by_curr_pic[i] =
						sps->used_by_curr_pic_lt_sps_flag[idx];
				} else {
					h.lt_poc_lsb[i] =
						(uint16_t)br_u(&br, poc_lsb_bits);
					h.lt_used_by_curr_pic[i] = br_u1(&br);
				}

				h.lt_msb_present[i] = br_u1(&br);
				if (h.lt_msb_present[i]) {
					if (!br_ue(&br, &v) || v > 0xffff)
						return -1;
					/* 7.4.7.1: 除首项外是累加的 */
					if (i == 0 || i == h.num_long_term_sps)
						h.lt_msb_cycle[i] = v;
					else
						h.lt_msb_cycle[i] =
							v + prev_msb_cycle;
					prev_msb_cycle = h.lt_msb_cycle[i];
				}
			}
			h.long_term_ref_pic_set_size =
				(uint16_t)(br_pos(&br) - before);
		}

		if (sps->temporal_mvp_enabled_flag)
			h.temporal_mvp_enabled_flag = br_u1(&br);
	}

	if (sps->sample_adaptive_offset_enabled_flag) {
		h.slice_sao_luma_flag = br_u1(&br);
		if (sps->chroma_format_idc != 0)
			h.slice_sao_chroma_flag = br_u1(&br);
	}

	h.num_ref_idx_l0_active_minus1 = pps->num_ref_idx_l0_default_active_minus1;
	h.num_ref_idx_l1_active_minus1 = pps->num_ref_idx_l1_default_active_minus1;
	h.collocated_from_l0_flag = true;

	if (h.slice_type == HEVC_SLICE_P || h.slice_type == HEVC_SLICE_B) {
		unsigned int num_pic_total_curr = 0;

		if (br_u1(&br)) {	/* num_ref_idx_active_override_flag */
			if (!br_ue(&br, &v) || v > 14)
				return -1;
			h.num_ref_idx_l0_active_minus1 = (uint8_t)v;
			if (h.slice_type == HEVC_SLICE_B) {
				if (!br_ue(&br, &v) || v > 14)
					return -1;
				h.num_ref_idx_l1_active_minus1 = (uint8_t)v;
			}
		}

		/* NumPicTotalCurr (7.4.7.2)，决定 list modification 的位宽 */
		for (i = 0; i < h.rps.num_negative_pics; i++)
			if (h.rps.used_by_curr_pic_s0[i])
				num_pic_total_curr++;
		for (i = 0; i < h.rps.num_positive_pics; i++)
			if (h.rps.used_by_curr_pic_s1[i])
				num_pic_total_curr++;
		for (i = 0; i < (unsigned int)h.num_long_term_sps +
				h.num_long_term_pics; i++)
			if (h.lt_used_by_curr_pic[i])
				num_pic_total_curr++;
		if (!num_pic_total_curr || num_pic_total_curr > sps->max_dec_pic_buffering_minus1)
			return -1;

		if (pps->lists_modification_present_flag &&
		    num_pic_total_curr > 1) {
			unsigned int bits = 0;

			while ((1u << bits) < num_pic_total_curr)
				bits++;

			h.rplm.ref_pic_list_modification_flag_l0 = br_u1(&br);
			if (h.rplm.ref_pic_list_modification_flag_l0)
				for (i = 0; i <= h.num_ref_idx_l0_active_minus1; i++) {
					h.rplm.list_entry_l0[i] =
						(uint8_t)br_u(&br, bits);
					if (h.rplm.list_entry_l0[i] >= num_pic_total_curr)
						return -1;
				}
			if (h.slice_type == HEVC_SLICE_B) {
				h.rplm.ref_pic_list_modification_flag_l1 =
					br_u1(&br);
				if (h.rplm.ref_pic_list_modification_flag_l1)
					for (i = 0;
					     i <= h.num_ref_idx_l1_active_minus1;
					     i++) {
						h.rplm.list_entry_l1[i] =
							(uint8_t)br_u(&br, bits);
						if (h.rplm.list_entry_l1[i] >= num_pic_total_curr)
							return -1;
					}
			}
		}

		if (h.slice_type == HEVC_SLICE_B)
			h.mvd_l1_zero_flag = br_u1(&br);
		if (pps->cabac_init_present_flag)
			h.cabac_init_flag = br_u1(&br);

		if (h.temporal_mvp_enabled_flag) {
			if (h.slice_type == HEVC_SLICE_B)
				h.collocated_from_l0_flag = br_u1(&br);
			else
				h.collocated_from_l0_flag = true;

			if ((h.collocated_from_l0_flag &&
			     h.num_ref_idx_l0_active_minus1 > 0) ||
			    (!h.collocated_from_l0_flag &&
			     h.num_ref_idx_l1_active_minus1 > 0)) {
				if (!br_ue(&br, &v) || v > (h.collocated_from_l0_flag ?
					    h.num_ref_idx_l0_active_minus1 : h.num_ref_idx_l1_active_minus1))
					return -1;
				h.collocated_ref_idx = (uint8_t)v;
			}
		}

		if ((pps->weighted_pred_flag && h.slice_type == HEVC_SLICE_P) ||
		    (pps->weighted_bipred_flag && h.slice_type == HEVC_SLICE_B)) {
			/* 7.3.6.3 pred_weight_table */
			unsigned int nl0 = h.num_ref_idx_l0_active_minus1 + 1u;
			unsigned int nl1 = h.num_ref_idx_l1_active_minus1 + 1u;
			bool luma_flag[HEVC_MAX_REFS], chroma_flag[HEVC_MAX_REFS];

			if (nl0 > HEVC_MAX_REFS || nl1 > HEVC_MAX_REFS)
				return -1;

			int chroma_denom;

			if (!br_ue(&br, &v) || v > 7)
				return -1;
			h.pwt.luma_log2_weight_denom = (uint8_t)v;
			if (sps->chroma_format_idc != 0) {
				if (!br_se(&br, &sv) || sv < -7 || sv > 7)
					return -1;
				h.pwt.delta_chroma_log2_weight_denom = (int8_t)sv;
			}
			/* 7.4.7.3: ChromaLog2WeightDenom 必须落在 [0,7] */
			chroma_denom = (int)h.pwt.luma_log2_weight_denom +
				       h.pwt.delta_chroma_log2_weight_denom;
			if (chroma_denom < 0 || chroma_denom > 7)
				return -1;

			for (i = 0; i < nl0; i++)
				luma_flag[i] = br_u1(&br);
			if (sps->chroma_format_idc != 0)
				for (i = 0; i < nl0; i++)
					chroma_flag[i] = br_u1(&br);
			else
				for (i = 0; i < nl0; i++)
					chroma_flag[i] = false;
			for (i = 0; i < nl0; i++) {
				if (luma_flag[i]) {
					if (!br_se(&br, &sv) || sv < -128 || sv > 127)
						return -1;
					h.pwt.delta_luma_weight_l0[i] = (int8_t)sv;
					if (!br_se(&br, &sv) || sv < -128 || sv > 127)
						return -1;
					h.pwt.luma_offset_l0[i] = (int8_t)sv;
				}
				if (chroma_flag[i]) {
					int j;

					for (j = 0; j < 2; j++) {
						int w, o;

						if (!br_se(&br, &sv) ||
						    sv < -128 || sv > 127)
							return -1;
						h.pwt.delta_chroma_weight_l0[i][j] =
							(int8_t)sv;
						if (!br_se(&br, &sv) ||
						    sv < -512 || sv > 511)
							return -1;
						/*
						 * 7.4.7.3: 码流里是 delta，交给
						 * 硬件(uapi chroma_offset)的是重
						 * 建值。权重全默认时公式退化成
						 * 恒等——所以只在带非零权重的帧
						 * 上出错，症状是色度整体小偏移。
						 */
						w = (1 << chroma_denom) +
						    h.pwt.delta_chroma_weight_l0[i][j];
						o = (int)sv -
						    ((128 * w) >> chroma_denom) + 128;
						h.pwt.chroma_offset_l0[i][j] =
							(int8_t)(o < -128 ? -128 :
								 o > 127 ? 127 : o);
					}
				}
			}

			if (h.slice_type == HEVC_SLICE_B) {
				for (i = 0; i < nl1; i++)
					luma_flag[i] = br_u1(&br);
				if (sps->chroma_format_idc != 0)
					for (i = 0; i < nl1; i++)
						chroma_flag[i] = br_u1(&br);
				else
					for (i = 0; i < nl1; i++)
						chroma_flag[i] = false;
				for (i = 0; i < nl1; i++) {
					if (luma_flag[i]) {
						if (!br_se(&br, &sv) ||
						    sv < -128 || sv > 127)
							return -1;
						h.pwt.delta_luma_weight_l1[i] =
							(int8_t)sv;
						if (!br_se(&br, &sv) ||
						    sv < -128 || sv > 127)
							return -1;
						h.pwt.luma_offset_l1[i] = (int8_t)sv;
					}
					if (chroma_flag[i]) {
						int j;

						for (j = 0; j < 2; j++) {
							int w, o;

							if (!br_se(&br, &sv) ||
							    sv < -128 || sv > 127)
								return -1;
							h.pwt.delta_chroma_weight_l1[i][j] =
								(int8_t)sv;
							if (!br_se(&br, &sv) ||
							    sv < -512 || sv > 511)
								return -1;
							/* 同 L0：delta → 重建值 */
							w = (1 << chroma_denom) +
							    h.pwt.delta_chroma_weight_l1[i][j];
							o = (int)sv -
							    ((128 * w) >> chroma_denom) + 128;
							h.pwt.chroma_offset_l1[i][j] =
								(int8_t)(o < -128 ? -128 :
									 o > 127 ? 127 : o);
						}
					}
				}
			}
		}

		if (!br_ue(&br, &v) || v > 4)
			return -1;
		h.five_minus_max_num_merge_cand = (uint8_t)v;
		/* motion_vector_resolution_control_idc 属于 SCC 扩展，本栈不支持 */
	}

	if (!br_se(&br, &sv) || sv < -87 || sv > 87)
		return -1;
	h.slice_qp_delta = (int8_t)sv;

	if (pps->slice_chroma_qp_offsets_present_flag) {
		if (!br_se(&br, &sv) || sv < -12 || sv > 12)
			return -1;
		h.slice_cb_qp_offset = (int8_t)sv;
		if (!br_se(&br, &sv) || sv < -12 || sv > 12)
			return -1;
		h.slice_cr_qp_offset = (int8_t)sv;
	}
	/* pps_slice_act_qp_offsets_present_flag 属于 SCC 扩展，PPS 里没解，跳过 */

	if (pps->deblocking_filter_override_enabled_flag)
		h.deblocking_filter_override_flag = br_u1(&br);

	h.slice_deblocking_filter_disabled_flag =
		pps->pps_deblocking_filter_disabled_flag;
	h.slice_beta_offset_div2 = pps->pps_beta_offset_div2;
	h.slice_tc_offset_div2 = pps->pps_tc_offset_div2;

	if (h.deblocking_filter_override_flag) {
		h.slice_deblocking_filter_disabled_flag = br_u1(&br);
		if (!h.slice_deblocking_filter_disabled_flag) {
			if (!br_se(&br, &sv) || sv < -6 || sv > 6)
				return -1;
			h.slice_beta_offset_div2 = (int8_t)sv;
			if (!br_se(&br, &sv) || sv < -6 || sv > 6)
				return -1;
			h.slice_tc_offset_div2 = (int8_t)sv;
		}
	}

	h.slice_loop_filter_across_slices_enabled_flag =
		pps->pps_loop_filter_across_slices_enabled_flag;
	if (pps->pps_loop_filter_across_slices_enabled_flag &&
	    (h.slice_sao_luma_flag || h.slice_sao_chroma_flag ||
	     !h.slice_deblocking_filter_disabled_flag))
		h.slice_loop_filter_across_slices_enabled_flag = br_u1(&br);

	if (pps->tiles_enabled_flag || pps->entropy_coding_sync_enabled_flag) {
		if (!br_ue(&br, &v) || v > 0xffff)
			return -1;
		if (v > HEVC_MAX_ENTRY_POINTS)
			return -1;
		h.num_entry_point_offsets = v;
		if (h.num_entry_point_offsets > 0) {
			uint32_t len_minus1;

			if (!br_ue(&br, &len_minus1) || len_minus1 > 31)
				return -1;
			for (i = 0; i < h.num_entry_point_offsets; i++) {
				uint32_t off;

				if (!br_read(&br, &off, len_minus1 + 1) || off == UINT32_MAX)
					return -1;
				h.entry_point_offset[i] = off + 1;
			}
		}
	}

	if (pps->slice_segment_header_extension_present_flag) {
		if (!br_ue(&br, &v) || v > 256)
			return -1;
		if (!br_skip(&br, v * 8))
			return -1;
	}

	/*
	 * byte_alignment(): 一个 1 位 + 若干 0 位补齐到字节边界。补完的位置就是
	 * slice 数据的起点。
	 */
	if (!br_u1(&br))
		return -1;
	while (!br_byte_aligned(&br))
		if (br_u1(&br))
			return -1;

	if (br.failed || br_remaining(&br) == 0)
		return -1;

	/*
	 * 都相对 NAL 起点(含 2 字节 NAL 头)，且按含 EPB 的原始字节流计 —— 提交
	 * 给硬件的就是原始 NAL。
	 */
	h.header_bit_size = br_pos(&br) + 16;
	h.data_byte_offset = h.header_bit_size / 8;
	uint64_t entry_bytes = 0;
	for (i = 0; i < h.num_entry_point_offsets; i++)
		entry_bytes += h.entry_point_offset[i];
	if (entry_bytes >= n->size - h.data_byte_offset)
		return -1;
	h.n_emulation_prevention_bytes = br_epb_count(&br);

	*out = h;
	return 0;
}

/* ---- 8.3.1 POC ---- */

int hevc_parser_compute_poc(struct hevc_parser *p, struct hevc_slice_hdr *h)
{
	const struct hevc_sps *sps = hevc_parser_sps_for_slice(p, h);
	int32_t max_poc_lsb, prev_lsb;
	int64_t prev_msb, msb;
	unsigned int i, n_lt;
	bool irap_no_rasl;

	if (!sps)
		return -1;
	max_poc_lsb = 1 << (sps->log2_max_pic_order_cnt_lsb_minus4 + 4);
	h->poc_lsb_mask = max_poc_lsb - 1;

	/*
	 * NoRaslOutputFlag：IDR/BLA 恒为 1，CRA 只在流首/断点后为 1。我们没有
	 * 跨序列断点的信息，按"首个 IRAP 之前没有可用参考"处理 —— 对循环播放
	 * 的素材(以 IDR 起头)是对的。
	 */
	irap_no_rasl = hevc_nal_is_idr(h->nal_unit_type) ||
		       hevc_nal_is_bla(h->nal_unit_type) ||
		       !p->poc_seeded;

	if (hevc_nal_is_idr(h->nal_unit_type)) {
		h->poc = 0;
	} else if (irap_no_rasl) {
		h->poc = h->pic_order_cnt_lsb;
	} else {
		prev_lsb = p->prev_tid0_poc_lsb;
		prev_msb = p->prev_tid0_poc_msb;

		if ((int32_t)h->pic_order_cnt_lsb < prev_lsb &&
		    (prev_lsb - (int32_t)h->pic_order_cnt_lsb) >= max_poc_lsb / 2)
			msb = prev_msb + max_poc_lsb;
		else if ((int32_t)h->pic_order_cnt_lsb > prev_lsb &&
			 ((int32_t)h->pic_order_cnt_lsb - prev_lsb) >
				 max_poc_lsb / 2)
			msb = prev_msb - max_poc_lsb;
		else
			msb = prev_msb;

		int64_t poc = msb + h->pic_order_cnt_lsb;
		if (msb < INT32_MIN || msb > INT32_MAX || poc > INT32_MAX)
			return -1;
		h->poc = (int32_t)poc;
	}

	for (i = 0; i < h->rps.num_negative_pics; i++)
		if ((int64_t)h->poc + h->rps.delta_poc_s0[i] < INT32_MIN)
			return -1;
	for (i = 0; i < h->rps.num_positive_pics; i++)
		if ((int64_t)h->poc + h->rps.delta_poc_s1[i] > INT32_MAX)
			return -1;
	n_lt = (unsigned int)h->num_long_term_sps + h->num_long_term_pics;
	for (i = 0; i < n_lt && i < HEVC_MAX_REFS; i++) {
		int64_t poc = h->lt_poc_lsb[i];
		if (h->lt_msb_present[i])
			poc += ((int64_t)h->poc - (h->poc & h->poc_lsb_mask)) -
				(int64_t)h->lt_msb_cycle[i] * max_poc_lsb;
		if (poc < INT32_MIN || poc > INT32_MAX)
			return -1;
		h->lt_poc[i] = (int32_t)poc;
	}

	/*
	 * 只有 TemporalId==0 且非 RASL/RADL/SLNR 的图像才更新 POC 基准
	 * (8.3.1)。nuh_temporal_id_plus1 == 1 即 TemporalId == 0。
	 */
	if (h->nuh_temporal_id_plus1 == 1 &&
	    h->nal_unit_type != HEVC_NAL_RASL_N &&
	    h->nal_unit_type != HEVC_NAL_RASL_R &&
	    h->nal_unit_type != HEVC_NAL_RADL_N &&
	    h->nal_unit_type != HEVC_NAL_RADL_R) {
		p->prev_tid0_poc_lsb = hevc_nal_is_idr(h->nal_unit_type) ?
			0 : (int32_t)h->pic_order_cnt_lsb;
		p->prev_tid0_poc_msb = h->poc - (hevc_nal_is_idr(h->nal_unit_type) ?
			0 : (int32_t)h->pic_order_cnt_lsb);
		p->poc_seeded = true;
	}

	return 0;
}
