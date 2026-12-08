/*
 * V4L2 stateless H.264 decode engine (request API) for cedrus.
 *
 * Derived from v4l2-request-test (GPLv3, Paul Kocialkowski) via
 * t113_self_parse. Single-planar only. 本文件与 uapi 版本无关——控制集的构造
 * 和提交都在 h264_ctrls.h 后面，按 SRGNVDEC_UAPI 选实现。
 *
 * Buffer model: CAPTURE buffer index == DPB slot (see h264_dpb.h), owned by
 * userspace between decodes — a slot is only QBUFed for the frame decoding
 * into it. OUTPUT (bitstream) buffers are a small round-robin pool, each with
 * a persistent media request fd. Decode is synchronous (one frame in flight).
 */

#ifndef _SRGNVDEC_VDEC_V4L2_H_
#define _SRGNVDEC_VDEC_V4L2_H_

#include <stdbool.h>
#include <stdint.h>

/*
 * 守卫在这里重复一遍而不是 include vdec.h：本头会被 vdec_v4l2.c 和调用方的
 * ioctl 代码一起 include <linux/videodev2.h> 使用，拉进 vdec.h 就把 5.4 的
 * stateless 结构体副本和系统头里的同名结构体塞进同一个编译单元(同名不同布局)。
 * 同理见 h264_ctrls.h 的前向声明。
 *
 * 硬报错而不给默认值：C 预处理器把未定义标识符在 #if 里当 0，"没传宏"会静默
 * 走 stable/linear 分支。
 */
#ifndef SRGNVDEC_UAPI_PRESTABLE
#error "SRGNVDEC_UAPI_PRESTABLE 未定义 —— 链 srgnvdec::srgnvdec 或用 pkg-config srgnvdec 取编译标志，别手抄 -I"
#endif

/*
 * CAPTURE 像素格式。F1C 的 cedrus 只能吐 MB32 tiled，靠 DEBE/DEFE 直读 tile；
 * D1s 的 cedrus 吐 linear NV12，而它的显示侧压根没声明 ALLWINNER_TILED
 * modifier(modetest 的 IN_FORMATS 里 NV12 只有 LINEAR)。两边各自只有一条零
 * 拷贝路，没有"优先哪个"的余地。
 *
 * 调用方建 FB 时的 modifier 必须跟这里走同一个开关(tiled ↔ ALLWINNER_TILED,
 * linear ↔ LINEAR)，改一处要连另一处一起改。
 */
#if SRGNVDEC_UAPI_PRESTABLE
#define VDEC_CAP_PIXFMT		V4L2_PIX_FMT_SUNXI_TILED_NV12
#else
#define VDEC_CAP_PIXFMT		V4L2_PIX_FMT_NV12
#endif

#include "vdec_codec.h"
#include "vdec_pp.h"

#define VDEC_MAX_CAP_BUFS	32
#define VDEC_MAX_OUT_BUFS	4

struct vdec_cap_buf {
	void *map;
	unsigned int length;
	int dmabuf_fd;
};

struct vdec_out_buf {
	void *map;
	unsigned int length;
	int request_fd;
};

struct vdec_ctx {
	const struct vdec_codec *codec;	/* vdec_open 时绑定，决定 OUTPUT fourcc 与控制表 */

	int video_fd;
	int media_fd;

	/* CAPTURE format as reported by the driver (见 VDEC_CAP_PIXFMT) */
	unsigned int cap_width;		/* == coded width (32-aligned) */
	unsigned int cap_height;	/* == coded height (32-aligned) */
	unsigned int cap_bytesperline;
	unsigned int cap_sizeimage;
	unsigned int cap_uv_offset;	/* luma plane size */
	unsigned int slow_threshold_us;	/* 0 = legacy 50ms diagnostic threshold */

	unsigned int cap_count;
	struct vdec_cap_buf cap[VDEC_MAX_CAP_BUFS];

	unsigned int out_count;
	unsigned int out_next;
	struct vdec_out_buf out[VDEC_MAX_OUT_BUFS];

	/* 后处理管线 + 借帧状态,见 vdec_pp.h;vdec_open 的 memset 即初值 */
	struct vdec_pp pp;
};

/*
 * Scan /dev/video* + /dev/media* for the cedrus decoder. Fills the two path
 * buffers. Returns 0 on success.
 */
int vdec_find_device(char *video_path, unsigned int video_path_len,
		     char *media_path, unsigned int media_path_len);

/*
 * Open the decoder and set everything up through STREAMON: formats
 * (codec->coded_pixfmt -> VDEC_CAP_PIXFMT), buffer allocation, capture dmabuf export,
 * per-output-slot request fds, explicit DECODE_MODE/START_CODE.
 * `out_size` is the OUTPUT sizeimage (max NAL per frame).
 */
int vdec_open(struct vdec_ctx *v, const struct vdec_codec *codec,
	      const char *video_path, const char *media_path,
	      unsigned int width, unsigned int height,
	      unsigned int cap_count, unsigned int out_count,
	      unsigned int out_size);

void vdec_close(struct vdec_ctx *v);

/*
 * Decode one frame (single slice, raw NAL without start code) into capture
 * slot `cap_slot`, tagging it with `ts` (the DPB reference timestamp).
 * Synchronous; returns 0 when the frame is decoded.
 */
/* ctrls 指向该 codec 的控制集结构体(struct vdec_h264_ctrls 等)，引擎只按
 * codec->frame_table() 的描述搬字节，不解释内容。 */
int vdec_decode(struct vdec_ctx *v, int cap_slot, uint64_t ts,
		const uint8_t *nal, unsigned int nal_size, void *ctrls);

#endif /* _SRGNVDEC_VDEC_V4L2_H_ */
