/*
 * codec 与 V4L2 引擎之间的接缝。
 *
 * vdec_v4l2.c 只管 buffer / request / ioctl，对码流一无所知：它拿到的是一块
 * 不透明的控制集内存(struct vdec_h264_ctrls 或 vdec_h265_ctrls)，加上一张
 * "哪个 CID 在这块内存的哪个偏移、多大"的描述表，照表填 v4l2_ext_control 就
 * 完事。加一种 codec = 加一个 struct vdec_codec 实例，引擎一行不用改。
 *
 * 控制集的结构体定义本身仍是 codec 各自的事(且与 uapi 版本相关)，不进这里。
 */

#ifndef _SRGNVDEC_VDEC_CODEC_H_
#define _SRGNVDEC_VDEC_CODEC_H_

#include <stdbool.h>
#include <stddef.h>

/* 一条 compound control 在控制集里的位置 */
struct vdec_ctrl_desc {
	unsigned int id;	/* V4L2_CID_* */
	unsigned int offset;	/* 控制集结构体内的字节偏移 */
	unsigned int size;	/* dynamic 时忽略，改问 codec->dyn_size() */
	/*
	 * 动态数组控制(V4L2_CTRL_FLAG_DYNAMIC_ARRAY)，长度逐帧变 —— HEVC 的
	 * ENTRY_POINT_OFFSETS 就是。驱动会拿元素个数跟 slice_params 里报的数
	 * 对账，对不上直接 -ERANGE。
	 */
	bool dynamic;
};

/* 一条整型 control */
struct vdec_ctrl_value {
	unsigned int id;
	int value;
};

struct vdec_codec {
	const char *name;

	/* OUTPUT 端的 fourcc：V4L2_PIX_FMT_{H264,HEVC}_SLICE */
	unsigned int coded_pixfmt;

	/* 控制集结构体大小，引擎据此做边界检查 */
	size_t ctrls_size;

	/* 每帧要塞进 request 的那几条，按该 uapi 该有的顺序 */
	const struct vdec_ctrl_desc *(*frame_table)(unsigned int *count);

	/* STREAMON 前设一次的 DECODE_MODE / START_CODE 等 */
	const struct vdec_ctrl_value *(*setup_table)(unsigned int *count);

	/*
	 * 本帧提交的 NAL 字节数。5.4 的 pre-stable uapi 要求写进 slice_params，
	 * stable uapi 走 QBUF 的 bytesused —— 那边是空实现。
	 */
	void (*set_slice_size)(void *ctrls, unsigned int size);

	/*
	 * 变长控制这一帧实际多少字节。返回 0 = 本帧不提交这条控制。
	 * 没有变长控制的 codec 留 NULL。
	 */
	unsigned int (*dyn_size)(const void *ctrls, unsigned int id);
};

extern const struct vdec_codec vdec_codec_h264;
#if SRGNVDEC_HAVE_H265
extern const struct vdec_codec vdec_codec_h265;
#endif

#endif /* _SRGNVDEC_VDEC_CODEC_H_ */
