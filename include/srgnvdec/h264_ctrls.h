/*
 * V4L2 stateless H.264 控制集的构造 —— 唯一与 uapi 版本相关的一层。
 *
 * 两条产线的 uapi 不同(见 vdec.h)，实现分别在 h264_ctrls_54.c 和
 * h264_ctrls_stable.c，由 CMake 的 SRGNVDEC_UAPI 二选一编入。parser 和 DPB
 * 只产出下面这些中立结构，不碰任何 v4l2_ 类型。
 *
 * 这里刻意只前向声明 struct vdec_h264_ctrls：本头不拉 vdec.h，vdec_v4l2.c 才
 * 能一边 include <linux/videodev2.h> 做 ioctl、一边不把系统头里的 stateless
 * 结构体和 5.4 自带副本拽进同一个编译单元(两者同名不同布局)。ioctl 全部留在
 * vdec_v4l2.c，平台实现只出纯数据 + 下面这张控制表。
 */

#ifndef _VDEC_H264_CTRLS_H_
#define _VDEC_H264_CTRLS_H_

#include <stdbool.h>
#include <stdint.h>

#include "vdec_codec.h"

#ifndef ARRAY_SIZE
#define ARRAY_SIZE(arr) (sizeof(arr) / sizeof((arr)[0]))
#endif

struct vdec_h264_ctrls;
struct h264_sps;
struct h264_pps;
struct h264_slice_hdr;
struct h264_poc;

/* 参考列表长度：两版 uapi 都是 32 项 */
#define H264_CTRLS_REF_LIST_LEN	32

/* DPB 表项的中立描述，由 h264_dpb.c 组装 */
struct h264_ref_desc {
	uint64_t ts;		/* OUTPUT 时间戳，驱动据此反查 capture buffer */
	int frame_num;
	int pic_num;		/* long_term 时是 long_term_frame_idx */
	int32_t top_poc;
	int32_t bottom_poc;
	bool long_term;
};

/* 帧级填充：sps/pps/slice header/POC → 控制集。ctrl 会被整体清零。 */
void h264_ctrls_fill(struct vdec_h264_ctrls *ctrl,
		     const struct h264_sps *sps, const struct h264_pps *pps,
		     const struct h264_slice_hdr *h,
		     const struct h264_poc *poc);

/* DPB 表；n <= 16 */
void h264_ctrls_set_dpb(struct vdec_h264_ctrls *ctrl,
			const struct h264_ref_desc *refs, int n);

/*
 * 参考列表。which = 0/1；idx[] 是 dpb[] 下标，长度 H264_CTRLS_REF_LIST_LEN，
 * 已由调用方按 num_ref_idx_lX_active 补齐(空位填 0)。
 */
void h264_ctrls_set_ref_list(struct vdec_h264_ctrls *ctrl, int which,
			     const uint8_t *idx);

/* 本帧提交的 NAL 字节数。stable uapi 走 QBUF 的 bytesused，此处空实现。 */
void h264_ctrls_set_slice_size(struct vdec_h264_ctrls *ctrl,
			       unsigned int size);

/*
 * 描述表用 vdec_codec.h 里的中立类型 —— 引擎照表填控制，不认识 H.264。
 * 这几个函数由 vdec_codec_h264 的函数指针引用，见 h264_codec.c。
 */
const struct vdec_ctrl_desc *h264_ctrls_frame_table(unsigned int *count);
const struct vdec_ctrl_value *h264_ctrls_setup_table(unsigned int *count);

#endif /* _VDEC_H264_CTRLS_H_ */
