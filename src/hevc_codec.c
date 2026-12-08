/*
 * vdec_codec_h265 —— 把 HEVC 控制集接到 codec 无关的引擎上。对称于 h264_codec.c。
 */

#include <stdint.h>

#include "hevc_ctrls.h"
#include "vdec_codec.h"

#define SRGNVDEC_FOURCC(a, b, c, d) \
	((uint32_t)(a) | ((uint32_t)(b) << 8) | \
	 ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))

/* V4L2_PIX_FMT_HEVC_SLICE */
#define PIXFMT_HEVC_SLICE	SRGNVDEC_FOURCC('S', '2', '6', '5')

static void hevc_codec_set_slice_size(void *ctrls, unsigned int size)
{
	hevc_ctrls_set_slice_size((struct vdec_h265_ctrls *)ctrls, size);
}

const struct vdec_codec vdec_codec_h265 = {
	.name           = "H.265",
	.coded_pixfmt   = PIXFMT_HEVC_SLICE,
	.ctrls_size     = sizeof(struct vdec_h265_ctrls),
	.frame_table    = hevc_ctrls_frame_table,
	.setup_table    = hevc_ctrls_setup_table,
	.set_slice_size = hevc_codec_set_slice_size,
	.dyn_size       = hevc_ctrls_dyn_size,
};
