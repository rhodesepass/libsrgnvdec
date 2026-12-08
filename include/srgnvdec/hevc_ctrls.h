/*
 * V4L2 stateless H.265 控制集的构造。
 *
 * 与 H.264 那侧不同，HEVC 只有 stable uapi 一份实现 —— 5.4 那代内核根本没有
 * HEVC stateless 控制，所以这里没有按 uapi 分流的两份实现，直接吃内核头。
 *
 * parser 和 DPB 只产出中立结构，转成 v4l2_ 类型全在 hevc_ctrls_stable.c。
 */

#ifndef _SRGNVDEC_HEVC_CTRLS_H_
#define _SRGNVDEC_HEVC_CTRLS_H_

#include <stdbool.h>
#include <stdint.h>

#include <linux/v4l2-controls.h>

#include "vdec_codec.h"
#include "hevc_parser.h"
#include "hevc_dpb.h"

/* 一帧份的控制集，按 request 提交 */
struct vdec_h265_ctrls {
	struct v4l2_ctrl_hevc_sps		sps;
	struct v4l2_ctrl_hevc_pps		pps;
	struct v4l2_ctrl_hevc_slice_params	slice_params;
	struct v4l2_ctrl_hevc_decode_params	decode_params;
	struct v4l2_ctrl_hevc_scaling_matrix	scaling_matrix;

	/*
	 * ENTRY_POINT_OFFSETS 是动态数组控制，元素个数逐帧变，驱动会拿它跟
	 * slice_params.num_entry_point_offsets 对账(对不上 -ERANGE)。数组本身
	 * 放这里，实际长度由 hevc_ctrls_dyn_size() 报给引擎。
	 */
	uint32_t	entry_point_offsets[HEVC_MAX_ENTRY_POINTS];
	unsigned int	n_entry_point_offsets;
};

/*
 * 帧级填充：sps/pps/slice header → 控制集。ctrl 会被整体清零。
 * nal_size 是提交给硬件的 NAL 字节数(含 2 字节 NAL 头)。
 */
void hevc_ctrls_fill(struct vdec_h265_ctrls *c, const struct hevc_sps *sps,
		     const struct hevc_pps *pps, const struct hevc_slice_hdr *h,
		     unsigned int nal_size);

/*
 * DPB 表 + 三组索引。entries/sets 由 hevc_dpb_begin_frame() 备好，
 * sets 里存的已经是 entries[] 的下标 —— uapi 的 poc_st_curr_* 要的正是下标，
 * 尽管字段名叫 poc。
 */
void hevc_ctrls_set_dpb(struct vdec_h265_ctrls *c,
			const struct hevc_dpb_entry *entries, int n,
			const struct hevc_ref_sets *sets);

/* 参考列表，元素同样是 entries[] 下标 */
void hevc_ctrls_set_ref_lists(struct vdec_h265_ctrls *c,
			      const uint8_t *l0, int n0,
			      const uint8_t *l1, int n1);

/* 见 vdec_codec.h：本帧提交的 NAL 字节数(HEVC 走 QBUF bytesused，空实现) */
void hevc_ctrls_set_slice_size(struct vdec_h265_ctrls *c, unsigned int size);

const struct vdec_ctrl_desc *hevc_ctrls_frame_table(unsigned int *count);
/* 见 vdec_codec.h 的 dyn_size */
unsigned int hevc_ctrls_dyn_size(const void *ctrls, unsigned int id);
const struct vdec_ctrl_value *hevc_ctrls_setup_table(unsigned int *count);

#endif /* _SRGNVDEC_HEVC_CTRLS_H_ */
