/*
 * 控制集填充 —— HEVC，stable uapi (D1s + cedrus on 7.x)。
 *
 * 纯搬字段：中立结构 → v4l2_ctrl_hevc_*。ioctl 全在 vdec_v4l2.c。
 */

#include <stddef.h>
#include <string.h>

#include "hevc_ctrls.h"

/* 供 srgnvdec_abi_ok() 对账用的那个标记在 h264_ctrls_*.c 里，此处不重复定义 */

#define FLAG_IF(cond, bit)	((cond) ? (bit) : 0ULL)
#define ARRAY_LEN(a)		(sizeof(a) / sizeof((a)[0]))

void hevc_ctrls_fill(struct vdec_h265_ctrls *c, const struct hevc_sps *sps,
		     const struct hevc_pps *pps, const struct hevc_slice_hdr *h,
		     unsigned int nal_size)
{
	struct v4l2_ctrl_hevc_sps *cs = &c->sps;
	struct v4l2_ctrl_hevc_pps *cp = &c->pps;
	struct v4l2_ctrl_hevc_slice_params *sl = &c->slice_params;
	struct v4l2_ctrl_hevc_decode_params *dp = &c->decode_params;
	unsigned int i;

	memset(c, 0, sizeof(*c));

	/* ---- SPS ---- */
	cs->video_parameter_set_id = sps->video_parameter_set_id;
	cs->seq_parameter_set_id = sps->seq_parameter_set_id;
	cs->pic_width_in_luma_samples = sps->pic_width_in_luma_samples;
	cs->pic_height_in_luma_samples = sps->pic_height_in_luma_samples;
	cs->bit_depth_luma_minus8 = sps->bit_depth_luma_minus8;
	cs->bit_depth_chroma_minus8 = sps->bit_depth_chroma_minus8;
	cs->log2_max_pic_order_cnt_lsb_minus4 = sps->log2_max_pic_order_cnt_lsb_minus4;
	cs->sps_max_dec_pic_buffering_minus1 = sps->max_dec_pic_buffering_minus1;
	cs->sps_max_num_reorder_pics = sps->max_num_reorder_pics;
	cs->sps_max_latency_increase_plus1 = sps->max_latency_increase_plus1;
	cs->log2_min_luma_coding_block_size_minus3 =
		sps->log2_min_luma_coding_block_size_minus3;
	cs->log2_diff_max_min_luma_coding_block_size =
		sps->log2_diff_max_min_luma_coding_block_size;
	cs->log2_min_luma_transform_block_size_minus2 =
		sps->log2_min_luma_transform_block_size_minus2;
	cs->log2_diff_max_min_luma_transform_block_size =
		sps->log2_diff_max_min_luma_transform_block_size;
	cs->max_transform_hierarchy_depth_inter = sps->max_transform_hierarchy_depth_inter;
	cs->max_transform_hierarchy_depth_intra = sps->max_transform_hierarchy_depth_intra;
	cs->pcm_sample_bit_depth_luma_minus1 = sps->pcm_sample_bit_depth_luma_minus1;
	cs->pcm_sample_bit_depth_chroma_minus1 = sps->pcm_sample_bit_depth_chroma_minus1;
	cs->log2_min_pcm_luma_coding_block_size_minus3 =
		sps->log2_min_pcm_luma_coding_block_size_minus3;
	cs->log2_diff_max_min_pcm_luma_coding_block_size =
		sps->log2_diff_max_min_pcm_luma_coding_block_size;
	cs->num_short_term_ref_pic_sets = sps->num_short_term_ref_pic_sets;
	cs->num_long_term_ref_pics_sps = sps->num_long_term_ref_pics_sps;
	cs->chroma_format_idc = sps->chroma_format_idc;
	cs->sps_max_sub_layers_minus1 = sps->max_sub_layers_minus1;
	cs->flags =
		FLAG_IF(sps->separate_colour_plane_flag,
			V4L2_HEVC_SPS_FLAG_SEPARATE_COLOUR_PLANE) |
		FLAG_IF(sps->scaling_list_enabled_flag,
			V4L2_HEVC_SPS_FLAG_SCALING_LIST_ENABLED) |
		FLAG_IF(sps->amp_enabled_flag, V4L2_HEVC_SPS_FLAG_AMP_ENABLED) |
		FLAG_IF(sps->sample_adaptive_offset_enabled_flag,
			V4L2_HEVC_SPS_FLAG_SAMPLE_ADAPTIVE_OFFSET) |
		FLAG_IF(sps->pcm_enabled_flag, V4L2_HEVC_SPS_FLAG_PCM_ENABLED) |
		FLAG_IF(sps->pcm_loop_filter_disabled_flag,
			V4L2_HEVC_SPS_FLAG_PCM_LOOP_FILTER_DISABLED) |
		FLAG_IF(sps->long_term_ref_pics_present_flag,
			V4L2_HEVC_SPS_FLAG_LONG_TERM_REF_PICS_PRESENT) |
		FLAG_IF(sps->temporal_mvp_enabled_flag,
			V4L2_HEVC_SPS_FLAG_SPS_TEMPORAL_MVP_ENABLED) |
		FLAG_IF(sps->strong_intra_smoothing_enabled_flag,
			V4L2_HEVC_SPS_FLAG_STRONG_INTRA_SMOOTHING_ENABLED);

	/* ---- PPS ---- */
	cp->pic_parameter_set_id = pps->pic_parameter_set_id;
	cp->num_extra_slice_header_bits = pps->num_extra_slice_header_bits;
	cp->num_ref_idx_l0_default_active_minus1 =
		pps->num_ref_idx_l0_default_active_minus1;
	cp->num_ref_idx_l1_default_active_minus1 =
		pps->num_ref_idx_l1_default_active_minus1;
	cp->init_qp_minus26 = pps->init_qp_minus26;
	cp->diff_cu_qp_delta_depth = pps->diff_cu_qp_delta_depth;
	cp->pps_cb_qp_offset = pps->cb_qp_offset;
	cp->pps_cr_qp_offset = pps->cr_qp_offset;
	cp->num_tile_columns_minus1 = pps->num_tile_columns_minus1;
	cp->num_tile_rows_minus1 = pps->num_tile_rows_minus1;
	/*
	 * column_width_minus1 / row_height_minus1 在 uapi 里是**派生值**(每个
	 * tile 有多少个 CTB)，不是 PPS 里那两个同名语法元素 —— 语法元素只在
	 * "tiles 开着且非均匀分布"时才存在。
	 *
	 * 照抄语法值会在 tiles 关闭时留下一片 0，而 cedrus 即使只开了 WPP
	 * (entropy_coding_sync)也会走 tile 路径，用它们算 TILE_END_CTB：全 0
	 * 就是"整幅图只有 1 个 CTB"，硬件直接解废，且驱动一声不吭。
	 *
	 * tiles 关闭时整幅图就是一个 tile，按 6.5.1 的均匀公式算正好覆盖全图。
	 */
	{
		unsigned int ncols = (unsigned int)pps->num_tile_columns_minus1 + 1;
		unsigned int nrows = (unsigned int)pps->num_tile_rows_minus1 + 1;
		unsigned int w = sps->pic_width_in_ctbs_y;
		unsigned int h = sps->pic_height_in_ctbs_y;

		if (!pps->tiles_enabled_flag || pps->uniform_spacing_flag) {
			for (i = 0; i < ncols && i < ARRAY_LEN(cp->column_width_minus1); i++)
				cp->column_width_minus1[i] = (uint8_t)
					(((i + 1) * w) / ncols - (i * w) / ncols - 1);
			for (i = 0; i < nrows && i < ARRAY_LEN(cp->row_height_minus1); i++)
				cp->row_height_minus1[i] = (uint8_t)
					(((i + 1) * h) / nrows - (i * h) / nrows - 1);
		} else {
			/* 显式给的只到倒数第二个，最后一个由总数扣出来 */
			unsigned int used = 0;

			for (i = 0; i + 1 < ncols && i < ARRAY_LEN(cp->column_width_minus1); i++) {
				cp->column_width_minus1[i] = pps->column_width_minus1[i];
				used += (unsigned int)pps->column_width_minus1[i] + 1;
			}
			if (ncols - 1 < ARRAY_LEN(cp->column_width_minus1))
				cp->column_width_minus1[ncols - 1] =
					(uint8_t)(w > used ? w - used - 1 : 0);

			used = 0;
			for (i = 0; i + 1 < nrows && i < ARRAY_LEN(cp->row_height_minus1); i++) {
				cp->row_height_minus1[i] = pps->row_height_minus1[i];
				used += (unsigned int)pps->row_height_minus1[i] + 1;
			}
			if (nrows - 1 < ARRAY_LEN(cp->row_height_minus1))
				cp->row_height_minus1[nrows - 1] =
					(uint8_t)(h > used ? h - used - 1 : 0);
		}
	}
	cp->pps_beta_offset_div2 = pps->pps_beta_offset_div2;
	cp->pps_tc_offset_div2 = pps->pps_tc_offset_div2;
	cp->log2_parallel_merge_level_minus2 = pps->log2_parallel_merge_level_minus2;
	cp->flags =
		FLAG_IF(pps->dependent_slice_segments_enabled_flag,
			V4L2_HEVC_PPS_FLAG_DEPENDENT_SLICE_SEGMENT_ENABLED) |
		FLAG_IF(pps->output_flag_present_flag,
			V4L2_HEVC_PPS_FLAG_OUTPUT_FLAG_PRESENT) |
		FLAG_IF(pps->sign_data_hiding_enabled_flag,
			V4L2_HEVC_PPS_FLAG_SIGN_DATA_HIDING_ENABLED) |
		FLAG_IF(pps->cabac_init_present_flag,
			V4L2_HEVC_PPS_FLAG_CABAC_INIT_PRESENT) |
		FLAG_IF(pps->constrained_intra_pred_flag,
			V4L2_HEVC_PPS_FLAG_CONSTRAINED_INTRA_PRED) |
		FLAG_IF(pps->transform_skip_enabled_flag,
			V4L2_HEVC_PPS_FLAG_TRANSFORM_SKIP_ENABLED) |
		FLAG_IF(pps->cu_qp_delta_enabled_flag,
			V4L2_HEVC_PPS_FLAG_CU_QP_DELTA_ENABLED) |
		FLAG_IF(pps->slice_chroma_qp_offsets_present_flag,
			V4L2_HEVC_PPS_FLAG_PPS_SLICE_CHROMA_QP_OFFSETS_PRESENT) |
		FLAG_IF(pps->weighted_pred_flag, V4L2_HEVC_PPS_FLAG_WEIGHTED_PRED) |
		FLAG_IF(pps->weighted_bipred_flag, V4L2_HEVC_PPS_FLAG_WEIGHTED_BIPRED) |
		FLAG_IF(pps->transquant_bypass_enabled_flag,
			V4L2_HEVC_PPS_FLAG_TRANSQUANT_BYPASS_ENABLED) |
		FLAG_IF(pps->tiles_enabled_flag, V4L2_HEVC_PPS_FLAG_TILES_ENABLED) |
		FLAG_IF(pps->entropy_coding_sync_enabled_flag,
			V4L2_HEVC_PPS_FLAG_ENTROPY_CODING_SYNC_ENABLED) |
		FLAG_IF(pps->loop_filter_across_tiles_enabled_flag,
			V4L2_HEVC_PPS_FLAG_LOOP_FILTER_ACROSS_TILES_ENABLED) |
		FLAG_IF(pps->pps_loop_filter_across_slices_enabled_flag,
			V4L2_HEVC_PPS_FLAG_PPS_LOOP_FILTER_ACROSS_SLICES_ENABLED) |
		FLAG_IF(pps->deblocking_filter_override_enabled_flag,
			V4L2_HEVC_PPS_FLAG_DEBLOCKING_FILTER_OVERRIDE_ENABLED) |
		FLAG_IF(pps->pps_deblocking_filter_disabled_flag,
			V4L2_HEVC_PPS_FLAG_PPS_DISABLE_DEBLOCKING_FILTER) |
		FLAG_IF(pps->lists_modification_present_flag,
			V4L2_HEVC_PPS_FLAG_LISTS_MODIFICATION_PRESENT) |
		FLAG_IF(pps->slice_segment_header_extension_present_flag,
			V4L2_HEVC_PPS_FLAG_SLICE_SEGMENT_HEADER_EXTENSION_PRESENT) |
		FLAG_IF(pps->deblocking_filter_control_present_flag,
			V4L2_HEVC_PPS_FLAG_DEBLOCKING_FILTER_CONTROL_PRESENT) |
		FLAG_IF(pps->uniform_spacing_flag, V4L2_HEVC_PPS_FLAG_UNIFORM_SPACING);

	/* ---- slice params ---- */
	sl->bit_size = nal_size * 8;
	sl->data_byte_offset = h->data_byte_offset;
	sl->num_entry_point_offsets = h->num_entry_point_offsets;
	c->n_entry_point_offsets = h->num_entry_point_offsets;
	if (c->n_entry_point_offsets > HEVC_MAX_ENTRY_POINTS)
		c->n_entry_point_offsets = HEVC_MAX_ENTRY_POINTS;
	for (i = 0; i < c->n_entry_point_offsets; i++)
		c->entry_point_offsets[i] = h->entry_point_offset[i];
	sl->nal_unit_type = h->nal_unit_type;
	sl->nuh_temporal_id_plus1 = h->nuh_temporal_id_plus1;
	sl->slice_type = h->slice_type;
	sl->colour_plane_id = h->colour_plane_id;
	sl->slice_pic_order_cnt = h->poc;
	sl->num_ref_idx_l0_active_minus1 = h->num_ref_idx_l0_active_minus1;
	sl->num_ref_idx_l1_active_minus1 = h->num_ref_idx_l1_active_minus1;
	sl->collocated_ref_idx = h->collocated_ref_idx;
	sl->five_minus_max_num_merge_cand = h->five_minus_max_num_merge_cand;
	sl->slice_qp_delta = h->slice_qp_delta;
	sl->slice_cb_qp_offset = h->slice_cb_qp_offset;
	sl->slice_cr_qp_offset = h->slice_cr_qp_offset;
	sl->slice_act_y_qp_offset = h->slice_act_y_qp_offset;
	sl->slice_act_cb_qp_offset = h->slice_act_cb_qp_offset;
	sl->slice_act_cr_qp_offset = h->slice_act_cr_qp_offset;
	sl->slice_beta_offset_div2 = h->slice_beta_offset_div2;
	sl->slice_tc_offset_div2 = h->slice_tc_offset_div2;
	sl->pic_struct = V4L2_HEVC_SEI_PIC_STRUCT_FRAME;
	sl->slice_segment_addr = h->slice_segment_addr;
	sl->short_term_ref_pic_set_size = h->short_term_ref_pic_set_size;
	sl->long_term_ref_pic_set_size = h->long_term_ref_pic_set_size;
	sl->flags =
		FLAG_IF(h->slice_sao_luma_flag,
			V4L2_HEVC_SLICE_PARAMS_FLAG_SLICE_SAO_LUMA) |
		FLAG_IF(h->slice_sao_chroma_flag,
			V4L2_HEVC_SLICE_PARAMS_FLAG_SLICE_SAO_CHROMA) |
		FLAG_IF(h->temporal_mvp_enabled_flag,
			V4L2_HEVC_SLICE_PARAMS_FLAG_SLICE_TEMPORAL_MVP_ENABLED) |
		FLAG_IF(h->mvd_l1_zero_flag,
			V4L2_HEVC_SLICE_PARAMS_FLAG_MVD_L1_ZERO) |
		FLAG_IF(h->cabac_init_flag,
			V4L2_HEVC_SLICE_PARAMS_FLAG_CABAC_INIT) |
		FLAG_IF(h->collocated_from_l0_flag,
			V4L2_HEVC_SLICE_PARAMS_FLAG_COLLOCATED_FROM_L0) |
		FLAG_IF(h->use_integer_mv_flag,
			V4L2_HEVC_SLICE_PARAMS_FLAG_USE_INTEGER_MV) |
		FLAG_IF(h->slice_deblocking_filter_disabled_flag,
			V4L2_HEVC_SLICE_PARAMS_FLAG_SLICE_DEBLOCKING_FILTER_DISABLED) |
		FLAG_IF(h->slice_loop_filter_across_slices_enabled_flag,
			V4L2_HEVC_SLICE_PARAMS_FLAG_SLICE_LOOP_FILTER_ACROSS_SLICES_ENABLED) |
		FLAG_IF(h->dependent_slice_segment_flag,
			V4L2_HEVC_SLICE_PARAMS_FLAG_DEPENDENT_SLICE_SEGMENT);

	/* 加权预测表 */
	{
		struct v4l2_hevc_pred_weight_table *w = &sl->pred_weight_table;
		const struct hevc_pred_weight_table *s = &h->pwt;

		w->luma_log2_weight_denom = s->luma_log2_weight_denom;
		w->delta_chroma_log2_weight_denom = s->delta_chroma_log2_weight_denom;
		for (i = 0; i < V4L2_HEVC_DPB_ENTRIES_NUM_MAX; i++) {
			w->delta_luma_weight_l0[i] = s->delta_luma_weight_l0[i];
			w->luma_offset_l0[i] = s->luma_offset_l0[i];
			w->delta_chroma_weight_l0[i][0] = s->delta_chroma_weight_l0[i][0];
			w->delta_chroma_weight_l0[i][1] = s->delta_chroma_weight_l0[i][1];
			w->chroma_offset_l0[i][0] = s->chroma_offset_l0[i][0];
			w->chroma_offset_l0[i][1] = s->chroma_offset_l0[i][1];
			w->delta_luma_weight_l1[i] = s->delta_luma_weight_l1[i];
			w->luma_offset_l1[i] = s->luma_offset_l1[i];
			w->delta_chroma_weight_l1[i][0] = s->delta_chroma_weight_l1[i][0];
			w->delta_chroma_weight_l1[i][1] = s->delta_chroma_weight_l1[i][1];
			w->chroma_offset_l1[i][0] = s->chroma_offset_l1[i][0];
			w->chroma_offset_l1[i][1] = s->chroma_offset_l1[i][1];
		}
	}

	/* ---- decode params ---- */
	dp->pic_order_cnt_val = h->poc;
	dp->short_term_ref_pic_set_size = h->short_term_ref_pic_set_size;
	dp->long_term_ref_pic_set_size = h->long_term_ref_pic_set_size;
	dp->num_delta_pocs_of_ref_rps_idx = h->num_delta_pocs_of_ref_rps_idx;
	dp->flags =
		FLAG_IF(hevc_nal_is_irap(h->nal_unit_type),
			V4L2_HEVC_DECODE_PARAM_FLAG_IRAP_PIC) |
		FLAG_IF(hevc_nal_is_idr(h->nal_unit_type),
			V4L2_HEVC_DECODE_PARAM_FLAG_IDR_PIC) |
		FLAG_IF(h->no_output_of_prior_pics_flag,
			V4L2_HEVC_DECODE_PARAM_FLAG_NO_OUTPUT_OF_PRIOR);

	/*
	 * scaling matrix：本栈不解 scaling_list_data(见 hevc_parser.c)，所以只
	 * 支持 flat 矩阵 —— 全 16，DC 也是 16。scaling_list_enabled_flag 为 1 的
	 * 流会解错，调用方应当在 open 前拒掉。
	 */
	memset(&c->scaling_matrix, 16, sizeof(c->scaling_matrix));
}

void hevc_ctrls_set_dpb(struct vdec_h265_ctrls *c,
			const struct hevc_dpb_entry *entries, int n,
			const struct hevc_ref_sets *sets)
{
	struct v4l2_ctrl_hevc_decode_params *dp = &c->decode_params;
	int i;

	if (n > V4L2_HEVC_DPB_ENTRIES_NUM_MAX)
		n = V4L2_HEVC_DPB_ENTRIES_NUM_MAX;

	for (i = 0; i < n; i++) {
		dp->dpb[i].timestamp = entries[i].ts;
		dp->dpb[i].pic_order_cnt_val = entries[i].poc;
		dp->dpb[i].field_pic = 0;	/* 逐行流，本栈不支持场编码 */
		dp->dpb[i].flags = entries[i].long_term ?
			V4L2_HEVC_DPB_ENTRY_LONG_TERM_REFERENCE : 0;
	}
	dp->num_active_dpb_entries = (uint8_t)n;

	dp->num_poc_st_curr_before = sets->n_st_before;
	dp->num_poc_st_curr_after = sets->n_st_after;
	dp->num_poc_lt_curr = sets->n_lt;
	for (i = 0; i < sets->n_st_before; i++)
		dp->poc_st_curr_before[i] = sets->st_before[i];
	for (i = 0; i < sets->n_st_after; i++)
		dp->poc_st_curr_after[i] = sets->st_after[i];
	for (i = 0; i < sets->n_lt; i++)
		dp->poc_lt_curr[i] = sets->lt[i];
}

void hevc_ctrls_set_ref_lists(struct vdec_h265_ctrls *c,
			      const uint8_t *l0, int n0,
			      const uint8_t *l1, int n1)
{
	int i;

	if (n0 > V4L2_HEVC_DPB_ENTRIES_NUM_MAX)
		n0 = V4L2_HEVC_DPB_ENTRIES_NUM_MAX;
	if (n1 > V4L2_HEVC_DPB_ENTRIES_NUM_MAX)
		n1 = V4L2_HEVC_DPB_ENTRIES_NUM_MAX;
	for (i = 0; i < n0; i++)
		c->slice_params.ref_idx_l0[i] = l0[i];
	for (i = 0; i < n1; i++)
		c->slice_params.ref_idx_l1[i] = l1[i];
}

void hevc_ctrls_set_slice_size(struct vdec_h265_ctrls *c, unsigned int size)
{
	/* 走 QBUF 的 bytesused；bit_size 已在 fill 里按 NAL 长度填过 */
	(void)c;
	(void)size;
}

#define CTRL_DESC(cid, member) \
	{ cid, (unsigned int)offsetof(struct vdec_h265_ctrls, member), \
	  (unsigned int)sizeof(((struct vdec_h265_ctrls *)0)->member), false }

static const struct vdec_ctrl_desc frame_table[] = {
	CTRL_DESC(V4L2_CID_STATELESS_HEVC_SPS,            sps),
	CTRL_DESC(V4L2_CID_STATELESS_HEVC_PPS,            pps),
	CTRL_DESC(V4L2_CID_STATELESS_HEVC_SCALING_MATRIX, scaling_matrix),
	CTRL_DESC(V4L2_CID_STATELESS_HEVC_DECODE_PARAMS,  decode_params),
	CTRL_DESC(V4L2_CID_STATELESS_HEVC_SLICE_PARAMS,   slice_params),
	/* 变长：长度问 hevc_ctrls_dyn_size()，为 0 时整条不提交 */
	{ V4L2_CID_STATELESS_HEVC_ENTRY_POINT_OFFSETS,
	  (unsigned int)offsetof(struct vdec_h265_ctrls, entry_point_offsets),
	  0, true },
};

unsigned int hevc_ctrls_dyn_size(const void *ctrls, unsigned int id)
{
	const struct vdec_h265_ctrls *c = ctrls;

	if (id == V4L2_CID_STATELESS_HEVC_ENTRY_POINT_OFFSETS)
		return c->n_entry_point_offsets * (unsigned int)sizeof(uint32_t);
	return 0;
}

const struct vdec_ctrl_desc *hevc_ctrls_frame_table(unsigned int *count)
{
	*count = sizeof(frame_table) / sizeof(frame_table[0]);
	return frame_table;
}

static const struct vdec_ctrl_value setup_table[] = {
	/* cedrus 两个都只支持这一种取值，显式设上省得依赖驱动默认 */
	{ V4L2_CID_STATELESS_HEVC_DECODE_MODE,
	  V4L2_STATELESS_HEVC_DECODE_MODE_SLICE_BASED },
	{ V4L2_CID_STATELESS_HEVC_START_CODE,
	  V4L2_STATELESS_HEVC_START_CODE_NONE },
};

const struct vdec_ctrl_value *hevc_ctrls_setup_table(unsigned int *count)
{
	*count = sizeof(setup_table) / sizeof(setup_table[0]);
	return setup_table;
}
