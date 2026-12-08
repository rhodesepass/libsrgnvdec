/*
 * vdec_codec_h264 —— 把 H.264 那套控制集接到 codec 无关的引擎上。
 *
 * 只有这一个文件同时认识 struct vdec_h264_ctrls 和 struct vdec_codec；
 * vdec_v4l2.c 那边全程只见 void *。
 */

/*
 * 刻意不 include <linux/videodev2.h>：本文件要 include vdec.h 拿
 * struct vdec_h264_ctrls，而 prestable 下那是包内自带的 5.4 副本，跟系统头里
 * 的同名结构体撞(同名不同布局)。这里只需要一个 fourcc 常量，自己拼即可。
 * 同理见 h264_ctrls.h 的前向声明、vdec_v4l2.h 的独立守卫。
 */
#include <stdint.h>

#include "vdec.h"
#include "h264_ctrls.h"
#include "vdec_codec.h"

#define SRGNVDEC_FOURCC(a, b, c, d) \
	((uint32_t)(a) | ((uint32_t)(b) << 8) | \
	 ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))

/* V4L2_PIX_FMT_H264_SLICE；5.4 的 uapi 头还没导出它(驱动侧当时是私有定义) */
#define PIXFMT_H264_SLICE	SRGNVDEC_FOURCC('S', '2', '6', '4')

/* vtable 收的是 void*，在这里落回具体类型 */
static void h264_codec_set_slice_size(void *ctrls, unsigned int size)
{
	h264_ctrls_set_slice_size((struct vdec_h264_ctrls *)ctrls, size);
}

const struct vdec_codec vdec_codec_h264 = {
	.name           = "H.264",
	.coded_pixfmt   = PIXFMT_H264_SLICE,
	.ctrls_size     = sizeof(struct vdec_h264_ctrls),
	.frame_table    = h264_ctrls_frame_table,
	.setup_table    = h264_ctrls_setup_table,
	.set_slice_size = h264_codec_set_slice_size,
};
