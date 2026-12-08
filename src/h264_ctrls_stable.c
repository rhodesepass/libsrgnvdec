/*
 * 控制集填充/提交 —— stable uapi (D1s + cedrus on 7.x)。
 *
 * 相对 5.4 pre-stable 的划分变化：帧不变量(frame_num / POC / marking 位数 /
 * 场标志)归 decode_params，slice_params 只留 slice 间可变的量，预测权重拆成
 * 独立控制。这样帧级驱动可以不解析 slice header。
 */

/* ioctl 全在 vdec_v4l2.c；这里只出纯数据，见 h264_ctrls.h 的说明。 */
#include <stddef.h>
#include <string.h>

#include "h264_ctrls.h"
#include "h264_ctrls_common.h"

/* 供 srgnvdec_abi_ok() 对账：调用方看到的宏与库实际编的必须一致，见 vdec.h */
const unsigned int srgnvdec_lib_uapi_prestable = 0;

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

	/*
	 * 预测权重是独立控制。cedrus 在 V4L2_H264_CTRL_PRED_WEIGHTS_REQUIRED
	 * 时直接读控制当前值，所以每帧都必须提交——上面的 memset 保证不带上一
	 * 帧残留。
	 */
	if (h->has_pred_weights) {
		ctrl->pred_weights.luma_log2_weight_denom =
			h->luma_log2_weight_denom;
		ctrl->pred_weights.chroma_log2_weight_denom =
			h->chroma_log2_weight_denom;
		ctrl->pred_weights.weight_factors[0] = h->weights[0];
		ctrl->pred_weights.weight_factors[1] = h->weights[1];
	}

	/* NAL 长度只经 QBUF 的 bytesused 传给驱动，无 size 字段。 */
	vsl->header_bit_size = 8 * 1 /* nal header byte */ +
		h->header_size - 8 * h->n_emulation_prevention_bytes;
	vsl->first_mb_in_slice = h->first_mb_in_slice;
	vsl->slice_type = h->slice_type % 5;
	vsl->colour_plane_id = h->colour_plane_id;
	vsl->redundant_pic_cnt = h->redundant_pic_cnt;
	vsl->cabac_init_idc = h->cabac_init_idc;
	vsl->slice_qp_delta = h->slice_qp_delta;
	vsl->slice_qs_delta = h->slice_qs_delta;
	vsl->disable_deblocking_filter_idc = h->disable_deblocking_filter_idc;
	vsl->slice_alpha_c0_offset_div2 = h->slice_alpha_c0_offset_div2;
	vsl->slice_beta_offset_div2 = h->slice_beta_offset_div2;
	vsl->num_ref_idx_l0_active_minus1 = h->num_ref_idx_l0_active_minus1;
	vsl->num_ref_idx_l1_active_minus1 = h->num_ref_idx_l1_active_minus1;
	vsl->flags = 0;
	if (h->direct_spatial_mv_pred_flag)
		vsl->flags |= V4L2_H264_SLICE_FLAG_DIRECT_SPATIAL_MV_PRED;
	if (h->sp_for_switch_flag)
		vsl->flags |= V4L2_H264_SLICE_FLAG_SP_FOR_SWITCH;

	vdp->nal_ref_idc = h->nal_ref_idc;
	vdp->frame_num = h->frame_num;
	vdp->top_field_order_cnt = poc->top_field_order_cnt;
	vdp->bottom_field_order_cnt = poc->bottom_field_order_cnt;
	vdp->idr_pic_id = h->idr_pic_id;
	vdp->pic_order_cnt_lsb = h->pic_order_cnt_lsb;
	vdp->delta_pic_order_cnt_bottom = h->delta_pic_order_cnt_bottom;
	vdp->delta_pic_order_cnt0 = h->delta_pic_order_cnt[0];
	vdp->delta_pic_order_cnt1 = h->delta_pic_order_cnt[1];
	vdp->dec_ref_pic_marking_bit_size = h->dec_ref_pic_marking_bit_size;
	vdp->pic_order_cnt_bit_size = h->pic_order_cnt_bit_size;
	vdp->flags = 0;
	if (h->idr)
		vdp->flags |= V4L2_H264_DECODE_PARAM_FLAG_IDR_PIC;
	/* cedrus 从这里取场标志(5.4 时在 slice_params.flags) */
	if (h->field_pic_flag)
		vdp->flags |= V4L2_H264_DECODE_PARAM_FLAG_FIELD_PIC;
	if (h->bottom_field_flag)
		vdp->flags |= V4L2_H264_DECODE_PARAM_FLAG_BOTTOM_FIELD;
	if (vsl->slice_type == V4L2_H264_SLICE_TYPE_P ||
	    vsl->slice_type == V4L2_H264_SLICE_TYPE_SP)
		vdp->flags |= V4L2_H264_DECODE_PARAM_FLAG_PFRAME;
	else if (vsl->slice_type == V4L2_H264_SLICE_TYPE_B)
		vdp->flags |= V4L2_H264_DECODE_PARAM_FLAG_BFRAME;
}

void h264_ctrls_set_dpb(struct vdec_h264_ctrls *ctrl,
			const struct h264_ref_desc *refs, int n)
{
	struct v4l2_ctrl_h264_decode_params *vdp = &ctrl->decode_params;
	int i;

	for (i = 0; i < n && i < V4L2_H264_NUM_DPB_ENTRIES; i++) {
		vdp->dpb[i].reference_ts = refs[i].ts;
		vdp->dpb[i].frame_num = refs[i].frame_num;
		/* pic_num 是 __u32，cedrus 不读，负 PicNum 回绕成大值无害 */
		vdp->dpb[i].pic_num = refs[i].pic_num;
		/* 帧解码：整帧都是参考，不区分场 */
		vdp->dpb[i].fields = V4L2_H264_FRAME_REF;
		vdp->dpb[i].top_field_order_cnt = refs[i].top_poc;
		vdp->dpb[i].bottom_field_order_cnt = refs[i].bottom_poc;
		vdp->dpb[i].flags = V4L2_H264_DPB_ENTRY_FLAG_VALID |
				    V4L2_H264_DPB_ENTRY_FLAG_ACTIVE |
				    (refs[i].long_term ?
				     V4L2_H264_DPB_ENTRY_FLAG_LONG_TERM : 0);
	}
}

/*
 * ref list 元素是 {fields, index}。fields 留 0 时 cedrus 只是不设 bottom-field
 * 位，画面照样出——但那是错的，帧参考必须是 V4L2_H264_FRAME_REF。
 */
void h264_ctrls_set_ref_list(struct vdec_h264_ctrls *ctrl, int which,
			     const uint8_t *idx)
{
	struct v4l2_h264_reference *out = which ?
		ctrl->slice_params.ref_pic_list1 :
		ctrl->slice_params.ref_pic_list0;
	int k;

	for (k = 0; k < H264_CTRLS_REF_LIST_LEN; k++) {
		out[k].index = idx[k];
		out[k].fields = V4L2_H264_FRAME_REF;
	}
}

void h264_ctrls_set_slice_size(struct vdec_h264_ctrls *ctrl, unsigned int size)
{
	/* 走 QBUF 的 bytesused (vb2_get_plane_payload)，控制里没有对应字段 */
	(void)ctrl;
	(void)size;
}

#define CTRL_DESC(cid, member) \
	{ (cid), offsetof(struct vdec_h264_ctrls, member), \
	  sizeof(((struct vdec_h264_ctrls *)0)->member), false }

static const struct vdec_ctrl_desc frame_table[] = {
	CTRL_DESC(V4L2_CID_STATELESS_H264_DECODE_PARAMS, decode_params),
	CTRL_DESC(V4L2_CID_STATELESS_H264_PPS, pps),
	CTRL_DESC(V4L2_CID_STATELESS_H264_SPS, sps),
	CTRL_DESC(V4L2_CID_STATELESS_H264_SCALING_MATRIX, scaling_matrix),
	CTRL_DESC(V4L2_CID_STATELESS_H264_PRED_WEIGHTS, pred_weights),
	CTRL_DESC(V4L2_CID_STATELESS_H264_SLICE_PARAMS, slice_params),
};

const struct vdec_ctrl_desc *h264_ctrls_frame_table(unsigned int *count)
{
	*count = ARRAY_SIZE(frame_table);
	return frame_table;
}

/* cedrus 的默认值就是这两个，但显式设置以明确契约 */
static const struct vdec_ctrl_value setup_table[] = {
	{ V4L2_CID_STATELESS_H264_DECODE_MODE,
	  V4L2_STATELESS_H264_DECODE_MODE_SLICE_BASED },
	{ V4L2_CID_STATELESS_H264_START_CODE,
	  V4L2_STATELESS_H264_START_CODE_NONE },
};

const struct vdec_ctrl_value *h264_ctrls_setup_table(unsigned int *count)
{
	*count = ARRAY_SIZE(setup_table);
	return setup_table;
}
