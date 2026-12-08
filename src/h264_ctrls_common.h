/*
 * 两版 uapi 中逐字相同的那部分控制填充。
 *
 * SPS / PPS / scaling matrix 的字段名与语义从 5.4 到 stable 没动过——变的只是
 * slice_params 与 decode_params 的分工。这些函数在两个实现里各编译一遍，各自
 * 看到自己那版的结构体定义，所以布局差异由编译器负责。
 *
 * 只给 h264_ctrls_54.c / h264_ctrls_stable.c 用。
 */

#ifndef _VDEC_H264_CTRLS_COMMON_H_
#define _VDEC_H264_CTRLS_COMMON_H_

#include <string.h>

#include "h264_parser.h"

/* stable uapi 把 PIC_ 前缀去掉了(同值)，语义也从"PPS 里有"放宽成"有非平坦矩阵" */
#ifndef V4L2_H264_PPS_FLAG_SCALING_MATRIX_PRESENT
#define V4L2_H264_PPS_FLAG_SCALING_MATRIX_PRESENT \
	V4L2_H264_PPS_FLAG_PIC_SCALING_MATRIX_PRESENT
#endif

static void h264_ctrls_fill_sps(struct v4l2_ctrl_h264_sps *vsps,
				const struct h264_sps *sps)
{
	vsps->profile_idc = sps->profile_idc;
	vsps->constraint_set_flags = sps->constraint_set_flags;
	vsps->level_idc = sps->level_idc;
	vsps->seq_parameter_set_id = sps->seq_parameter_set_id;
	vsps->chroma_format_idc = sps->chroma_format_idc;
	vsps->bit_depth_luma_minus8 = sps->bit_depth_luma_minus8;
	vsps->bit_depth_chroma_minus8 = sps->bit_depth_chroma_minus8;
	vsps->log2_max_frame_num_minus4 = sps->log2_max_frame_num_minus4;
	vsps->pic_order_cnt_type = sps->pic_order_cnt_type;
	vsps->log2_max_pic_order_cnt_lsb_minus4 =
		sps->log2_max_pic_order_cnt_lsb_minus4;
	vsps->max_num_ref_frames = sps->max_num_ref_frames;
	vsps->num_ref_frames_in_pic_order_cnt_cycle =
		sps->num_ref_frames_in_pic_order_cnt_cycle;
	memcpy(vsps->offset_for_ref_frame, sps->offset_for_ref_frame,
	       sizeof(vsps->offset_for_ref_frame));
	vsps->offset_for_non_ref_pic = sps->offset_for_non_ref_pic;
	vsps->offset_for_top_to_bottom_field = sps->offset_for_top_to_bottom_field;
	vsps->pic_width_in_mbs_minus1 = sps->pic_width_in_mbs_minus1;
	vsps->pic_height_in_map_units_minus1 = sps->pic_height_in_map_units_minus1;
	vsps->flags = 0;
	if (sps->separate_colour_plane_flag)
		vsps->flags |= V4L2_H264_SPS_FLAG_SEPARATE_COLOUR_PLANE;
	if (sps->qpprime_y_zero_transform_bypass_flag)
		vsps->flags |= V4L2_H264_SPS_FLAG_QPPRIME_Y_ZERO_TRANSFORM_BYPASS;
	if (sps->delta_pic_order_always_zero_flag)
		vsps->flags |= V4L2_H264_SPS_FLAG_DELTA_PIC_ORDER_ALWAYS_ZERO;
	if (sps->gaps_in_frame_num_value_allowed_flag)
		vsps->flags |= V4L2_H264_SPS_FLAG_GAPS_IN_FRAME_NUM_VALUE_ALLOWED;
	if (sps->frame_mbs_only_flag)
		vsps->flags |= V4L2_H264_SPS_FLAG_FRAME_MBS_ONLY;
	if (sps->mb_adaptive_frame_field_flag)
		vsps->flags |= V4L2_H264_SPS_FLAG_MB_ADAPTIVE_FRAME_FIELD;
	if (sps->direct_8x8_inference_flag)
		vsps->flags |= V4L2_H264_SPS_FLAG_DIRECT_8X8_INFERENCE;
}

static void h264_ctrls_fill_pps(struct v4l2_ctrl_h264_pps *vpps,
				const struct h264_sps *sps,
				const struct h264_pps *pps)
{
	vpps->pic_parameter_set_id = pps->pic_parameter_set_id;
	vpps->seq_parameter_set_id = pps->seq_parameter_set_id;
	vpps->num_slice_groups_minus1 = pps->num_slice_groups_minus1;
	vpps->num_ref_idx_l0_default_active_minus1 =
		pps->num_ref_idx_l0_default_active_minus1;
	vpps->num_ref_idx_l1_default_active_minus1 =
		pps->num_ref_idx_l1_default_active_minus1;
	vpps->weighted_bipred_idc = pps->weighted_bipred_idc;
	vpps->pic_init_qp_minus26 = pps->pic_init_qp_minus26;
	vpps->pic_init_qs_minus26 = pps->pic_init_qs_minus26;
	vpps->chroma_qp_index_offset = pps->chroma_qp_index_offset;
	vpps->second_chroma_qp_index_offset = pps->second_chroma_qp_index_offset;
	vpps->flags = 0;
	if (pps->entropy_coding_mode_flag)
		vpps->flags |= V4L2_H264_PPS_FLAG_ENTROPY_CODING_MODE;
	if (pps->bottom_field_pic_order_in_frame_present_flag)
		vpps->flags |= V4L2_H264_PPS_FLAG_BOTTOM_FIELD_PIC_ORDER_IN_FRAME_PRESENT;
	if (pps->weighted_pred_flag)
		vpps->flags |= V4L2_H264_PPS_FLAG_WEIGHTED_PRED;
	if (pps->deblocking_filter_control_present_flag)
		vpps->flags |= V4L2_H264_PPS_FLAG_DEBLOCKING_FILTER_CONTROL_PRESENT;
	if (pps->constrained_intra_pred_flag)
		vpps->flags |= V4L2_H264_PPS_FLAG_CONSTRAINED_INTRA_PRED;
	if (pps->redundant_pic_cnt_present_flag)
		vpps->flags |= V4L2_H264_PPS_FLAG_REDUNDANT_PIC_CNT_PRESENT;
	if (pps->transform_8x8_mode_flag)
		vpps->flags |= V4L2_H264_PPS_FLAG_TRANSFORM_8X8_MODE;
	if (pps->pic_scaling_matrix_present_flag ||
	    sps->seq_scaling_matrix_present_flag)
		vpps->flags |= V4L2_H264_PPS_FLAG_SCALING_MATRIX_PRESENT;
}

/*
 * Scaling matrix (raster order)。优先 PPS 的表，其次 SPS 的，都没有则平坦 16
 * (无缩放矩阵时规范的 Flat_4x4_16 / Flat_8x8_16 默认)。
 */
static void h264_ctrls_fill_scaling(struct v4l2_ctrl_h264_scaling_matrix *vsm,
				    const struct h264_sps *sps,
				    const struct h264_pps *pps)
{
	if (pps->pic_scaling_matrix_present_flag) {
		memcpy(vsm->scaling_list_4x4, pps->scaling_list_4x4,
		       sizeof(vsm->scaling_list_4x4));
		memcpy(vsm->scaling_list_8x8, pps->scaling_list_8x8,
		       sizeof(vsm->scaling_list_8x8));
	} else if (sps->seq_scaling_matrix_present_flag) {
		memcpy(vsm->scaling_list_4x4, sps->scaling_list_4x4,
		       sizeof(vsm->scaling_list_4x4));
		memcpy(vsm->scaling_list_8x8, sps->scaling_list_8x8,
		       sizeof(vsm->scaling_list_8x8));
	} else {
		memset(vsm, 16, sizeof(*vsm));
	}
}

#endif /* _VDEC_H264_CTRLS_COMMON_H_ */
