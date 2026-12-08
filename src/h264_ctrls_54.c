/*
 * 控制集填充/提交 —— 5.4 pre-stable uapi (F1C200s + cedrus on 5.4.99)。
 *
 * 这版的划分：frame_num / POC / marking 位数 / 预测权重全在 slice_params，
 * decode_params 只剩 dpb + num_slices + nal_ref_idc + POC + flags。stable
 * uapi 把前者搬去了 decode_params，勿按新内核"修正"本文件。
 */

/*
 * 刻意不 include <linux/videodev2.h>：新一点的内核头会把同名的 stateless 结构
 * 体拉进来，跟下面这套自带副本布局不同。ioctl 全在 vdec_v4l2.c。
 */
#include <stddef.h>
#include <string.h>

#include "h264_ctrls.h"
#include "h264_ctrls_common.h"

/* 供 srgnvdec_abi_ok() 对账：调用方看到的宏与库实际编的必须一致，见 vdec.h */
const unsigned int srgnvdec_lib_uapi_prestable = 1;

void h264_ctrls_fill(struct vdec_h264_ctrls *ctrl,
		     const struct h264_sps *sps, const struct h264_pps *pps,
		     const struct h264_slice_hdr *h,
		     const struct h264_poc *poc)
{
	struct v4l2_ctrl_h264_slice_params *vsl = &ctrl->slice_params;
	struct v4l2_ctrl_h264_decode_params *vdp = &ctrl->decode_params;

	memset(ctrl, 0, sizeof(*ctrl));

	h264_ctrls_fill_sps(&ctrl->sps, sps);
	h264_ctrls_fill_pps(&ctrl->pps, sps, pps);
	h264_ctrls_fill_scaling(&ctrl->scaling_matrix, sps, pps);

	/* 预测权重内联在 slice_params，无独立控制 */
	if (h->has_pred_weights) {
		vsl->pred_weight_table.luma_log2_weight_denom =
			h->luma_log2_weight_denom;
		vsl->pred_weight_table.chroma_log2_weight_denom =
			h->chroma_log2_weight_denom;
		vsl->pred_weight_table.weight_factors[0] = h->weights[0];
		vsl->pred_weight_table.weight_factors[1] = h->weights[1];
	}

	/* size 由 h264_ctrls_set_slice_size() 填；start_byte_offset 恒 0。 */
	vsl->header_bit_size = 8 * 1 /* nal header byte */ +
		h->header_size - 8 * h->n_emulation_prevention_bytes;
	vsl->first_mb_in_slice = h->first_mb_in_slice;
	vsl->slice_type = h->slice_type % 5;
	vsl->pic_parameter_set_id = h->pic_parameter_set_id;
	vsl->colour_plane_id = h->colour_plane_id;
	vsl->redundant_pic_cnt = h->redundant_pic_cnt;
	vsl->frame_num = h->frame_num;
	vsl->idr_pic_id = h->idr_pic_id;
	vsl->pic_order_cnt_lsb = h->pic_order_cnt_lsb;
	vsl->delta_pic_order_cnt_bottom = h->delta_pic_order_cnt_bottom;
	vsl->delta_pic_order_cnt0 = h->delta_pic_order_cnt[0];
	vsl->delta_pic_order_cnt1 = h->delta_pic_order_cnt[1];
	vsl->dec_ref_pic_marking_bit_size = h->dec_ref_pic_marking_bit_size;
	vsl->pic_order_cnt_bit_size = h->pic_order_cnt_bit_size;
	vsl->cabac_init_idc = h->cabac_init_idc;
	vsl->slice_qp_delta = h->slice_qp_delta;
	vsl->slice_qs_delta = h->slice_qs_delta;
	vsl->disable_deblocking_filter_idc = h->disable_deblocking_filter_idc;
	vsl->slice_alpha_c0_offset_div2 = h->slice_alpha_c0_offset_div2;
	vsl->slice_beta_offset_div2 = h->slice_beta_offset_div2;
	vsl->num_ref_idx_l0_active_minus1 = h->num_ref_idx_l0_active_minus1;
	vsl->num_ref_idx_l1_active_minus1 = h->num_ref_idx_l1_active_minus1;
	vsl->flags = 0;
	if (h->field_pic_flag)
		vsl->flags |= V4L2_H264_SLICE_FLAG_FIELD_PIC;
	if (h->bottom_field_flag)
		vsl->flags |= V4L2_H264_SLICE_FLAG_BOTTOM_FIELD;
	if (h->direct_spatial_mv_pred_flag)
		vsl->flags |= V4L2_H264_SLICE_FLAG_DIRECT_SPATIAL_MV_PRED;
	if (h->sp_for_switch_flag)
		vsl->flags |= V4L2_H264_SLICE_FLAG_SP_FOR_SWITCH;

	vdp->nal_ref_idc = h->nal_ref_idc;
	vdp->num_slices = 1;
	vdp->top_field_order_cnt = poc->top_field_order_cnt;
	vdp->bottom_field_order_cnt = poc->bottom_field_order_cnt;
	vdp->flags = 0;
	if (h->idr)
		vdp->flags |= V4L2_H264_DECODE_PARAM_FLAG_IDR_PIC;
}

void h264_ctrls_set_dpb(struct vdec_h264_ctrls *ctrl,
			const struct h264_ref_desc *refs, int n)
{
	struct v4l2_ctrl_h264_decode_params *vdp = &ctrl->decode_params;
	int i;

	for (i = 0; i < n && i < 16; i++) {
		vdp->dpb[i].reference_ts = refs[i].ts;
		vdp->dpb[i].frame_num = refs[i].frame_num;
		/* pic_num 是 __u16，cedrus 不读，负 PicNum 截断无害 */
		vdp->dpb[i].pic_num = refs[i].pic_num;
		vdp->dpb[i].top_field_order_cnt = refs[i].top_poc;
		vdp->dpb[i].bottom_field_order_cnt = refs[i].bottom_poc;
		vdp->dpb[i].flags = V4L2_H264_DPB_ENTRY_FLAG_VALID |
				    V4L2_H264_DPB_ENTRY_FLAG_ACTIVE |
				    (refs[i].long_term ?
				     V4L2_H264_DPB_ENTRY_FLAG_LONG_TERM : 0);
	}
}

/* 这版的 ref list 是裸 __u8 dpb 下标数组 */
void h264_ctrls_set_ref_list(struct vdec_h264_ctrls *ctrl, int which,
			     const uint8_t *idx)
{
	__u8 *out = which ? ctrl->slice_params.ref_pic_list1 :
			    ctrl->slice_params.ref_pic_list0;

	memcpy(out, idx, H264_CTRLS_REF_LIST_LEN);
}

void h264_ctrls_set_slice_size(struct vdec_h264_ctrls *ctrl, unsigned int size)
{
	ctrl->slice_params.size = size;
	ctrl->slice_params.start_byte_offset = 0;
}

#define CTRL_DESC(cid, member) \
	{ (cid), offsetof(struct vdec_h264_ctrls, member), \
	  sizeof(((struct vdec_h264_ctrls *)0)->member), false }

static const struct vdec_ctrl_desc frame_table[] = {
	CTRL_DESC(V4L2_CID_MPEG_VIDEO_H264_DECODE_PARAMS, decode_params),
	CTRL_DESC(V4L2_CID_MPEG_VIDEO_H264_PPS, pps),
	CTRL_DESC(V4L2_CID_MPEG_VIDEO_H264_SPS, sps),
	CTRL_DESC(V4L2_CID_MPEG_VIDEO_H264_SCALING_MATRIX, scaling_matrix),
	CTRL_DESC(V4L2_CID_MPEG_VIDEO_H264_SLICE_PARAMS, slice_params),
};

const struct vdec_ctrl_desc *h264_ctrls_frame_table(unsigned int *count)
{
	*count = ARRAY_SIZE(frame_table);
	return frame_table;
}

/* cedrus 的默认值就是这两个，但显式设置以明确契约 */
static const struct vdec_ctrl_value setup_table[] = {
	{ V4L2_CID_MPEG_VIDEO_H264_DECODE_MODE,
	  V4L2_MPEG_VIDEO_H264_DECODE_MODE_SLICE_BASED },
	{ V4L2_CID_MPEG_VIDEO_H264_START_CODE,
	  V4L2_MPEG_VIDEO_H264_START_CODE_NONE },
};

const struct vdec_ctrl_value *h264_ctrls_setup_table(unsigned int *count)
{
	*count = ARRAY_SIZE(setup_table);
	return setup_table;
}
