/*
 * Shared definitions for the self-contained H.264/MP4 decode stack.
 *
 * Ported from t113_self_parse。两条产线的 stateless H.264 uapi 不同，此处按
 * uapi 版本选头并定义控制集；填充/提交逻辑在 h264_ctrls_{54,stable}.c，其余
 * 文件 (parser / dpb / vdec_v4l2) 与 uapi 版本无关。
 *
 *   F1C200s + 5.4.99: pre-stable uapi，内核从未导出，自带副本
 *                     (h264-ctrls-5.4.h)。该 sysroot 的 v4l2-controls.h 里
 *                     没有这些结构体，副本不撞名。
 *   D1s + 7.x:        stable uapi (5.11 定型)，内核头直接提供。
 */

#ifndef _SRGNVDEC_VDEC_H_
#define _SRGNVDEC_VDEC_H_

/*
 * 构建分支全部由 CMake 传进来（target srgnvdec::srgnvdec 的 PUBLIC 定义，或
 * pkg-config srgnvdec 的 Cflags），包里没有生成的 config.h。
 *
 * 这里必须硬报错而不是给默认值：C 预处理器把未定义的标识符在 #if 里当 0，
 * 也就是"没传宏"会静默走 stable 分支 —— 在 F1C 上就是按错的布局填控制集，
 * 编译器一声不吭。
 */
#ifndef SRGNVDEC_UAPI_PRESTABLE
#error "SRGNVDEC_UAPI_PRESTABLE 未定义 —— 链 srgnvdec::srgnvdec 或用 pkg-config srgnvdec 取编译标志，别手抄 -I"
#endif

#if SRGNVDEC_UAPI_PRESTABLE
#include "h264-ctrls-5.4.h"
#else
#include <linux/v4l2-controls.h>
#endif

#ifndef ARRAY_SIZE
#define ARRAY_SIZE(arr) (sizeof(arr) / sizeof((arr)[0]))
#endif

/*
 * 库编译时实际选的 uapi。#error 只能挡住"完全没传"，挡不住"传了但和库不一致"
 * （手写 Makefile 抄错、项目里另有同名宏）。那种错配编译器不会吭声，症状是
 * ioctl 收到一堆错位的控制值，所以启动时对一次账。
 */
extern const unsigned int srgnvdec_lib_uapi_prestable;

/* 库自己的版本串。不做成宏：那不是构建分支，没必要进调用方的 -D。 */
const char *srgnvdec_version(void);

static inline int srgnvdec_abi_ok(void)
{
	return srgnvdec_lib_uapi_prestable ==
	       (unsigned int)SRGNVDEC_UAPI_PRESTABLE;
}

/* One frame's worth of controls, submitted per request. */
struct vdec_h264_ctrls {
	struct v4l2_ctrl_h264_decode_params decode_params;
	struct v4l2_ctrl_h264_pps pps;
	struct v4l2_ctrl_h264_scaling_matrix scaling_matrix;
	struct v4l2_ctrl_h264_slice_params slice_params;
	struct v4l2_ctrl_h264_sps sps;
#if !SRGNVDEC_UAPI_PRESTABLE
	/* stable uapi 把预测权重从 slice_params 拆成了独立控制 */
	struct v4l2_ctrl_h264_pred_weights pred_weights;
#endif
};

#endif /* _SRGNVDEC_VDEC_H_ */
