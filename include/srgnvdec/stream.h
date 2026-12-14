#ifndef _SRGNVDEC_STREAM_H_
#define _SRGNVDEC_STREAM_H_

#include <stdbool.h>
#include <stdint.h>

#include "vdec_pp.h"

enum srgnvdec_stream_codec {
	SRGNVDEC_STREAM_CODEC_UNKNOWN = 0,
	SRGNVDEC_STREAM_CODEC_H264,
	SRGNVDEC_STREAM_CODEC_H265,
};

enum srgnvdec_stream_result {
	SRGNVDEC_STREAM_OK = 0,
	SRGNVDEC_STREAM_SKIP = 1,
	SRGNVDEC_STREAM_AGAIN = 2,
	SRGNVDEC_STREAM_ERROR = -1,
	SRGNVDEC_STREAM_SOURCE_LOST = -2,
	SRGNVDEC_STREAM_UNSUPPORTED = -3,
	SRGNVDEC_STREAM_LIMIT = -4,
};

struct srgnvdec_stream_info {
	enum srgnvdec_stream_codec codec;
	unsigned int coded_width;
	unsigned int coded_height;
	unsigned int display_width;
	unsigned int display_height;
	unsigned int max_ref_frames;
	unsigned int reorder_depth;
	unsigned int capture_buffers;
	unsigned int capture_floor;
	unsigned int sample_count;
	unsigned int max_au_size;
	uint32_t frame_duration_us;
	int64_t duration_us;
	unsigned int mv_bytes_per_capture;
};

struct srgnvdec_stream_config {
	const char *video_path;
	const char *media_path;
	unsigned int capture_buffers;
	unsigned int output_buffers;
	unsigned int output_buffer_size;
	unsigned int slow_threshold_us;
	/* Warm a bounded extent after sample 0 of the chosen NAND startup movie. */
	bool prefetch_nand_startup;
};

struct srgnvdec_stream;

typedef int (*srgnvdec_stream_wait_fn)(void *arg);

/* open 校验容器、参数集和首个图像的切片头，调用方可在打开硬件前安排内存预算。 */
int srgnvdec_stream_open(struct srgnvdec_stream **stream, const char *path,
			 const struct srgnvdec_stream_info **info);
/* D1s 4 KiB 页。包含 Cedrus 延迟申请的 MV 表与工作区。单次 G2D 翻转的
 * 输出池计入 pp_buffers，直出传 0。仅估算 DMA 分配量。 */
int srgnvdec_d1s_estimate_dma_bytes(const struct srgnvdec_stream_info *info,
			      unsigned int capture_buffers, unsigned int output_buffers,
			      unsigned int output_buffer_size, unsigned int pp_buffers,
			      uint64_t *bytes);
/* start 才申请 V4L2 buffer；video_path/media_path 同时为空时自动探测 cedrus。 */
int srgnvdec_stream_start(struct srgnvdec_stream *stream,
			  const struct srgnvdec_stream_config *config);
void srgnvdec_stream_close(struct srgnvdec_stream *stream);
#if SRGNVDEC_HAVE_H265
/* hvcC 配置一次，每次提交一幅完整的长度前缀 AU，时间由实时源控制。 */
int srgnvdec_stream_open_hevc_live(struct srgnvdec_stream **out,
				   const uint8_t *hvcc, unsigned int size);
int srgnvdec_stream_decode_hevc_au(struct srgnvdec_stream *stream,
				   const uint8_t *au, unsigned int size);
#endif

const struct srgnvdec_stream_info *
srgnvdec_stream_get_info(const struct srgnvdec_stream *stream);
bool srgnvdec_stream_sample_is_sync(const struct srgnvdec_stream *stream,
				    unsigned int sample_index);

/*
 * seek:丢掉全部解码状态,准备从任意 sync sample 重新起步。sample 游标在调用方
 * 手里(decode_sample 是显式传下标的),库只负责把内部状态摆回"能吃一个
 * IDR/IRAP"。复位后 DPB 是空的,next_output 返回 -1,不需要额外排空。start 之前
 * 调用返回 -1。
 *
 * 已 frame_acquire 的帧不受影响:它们的槽位继续占位,画面因此在 seek 期间定格而
 * 不黑屏,显示侧照常 release。但 next_output 已经返回、尚未 frame_acquire 的槽位
 * 号在复位后失效,调用方必须先把它丢掉。
 */
int srgnvdec_stream_reset(struct srgnvdec_stream *stream);

/*
 * 时间与解码顺序 sample 下标的换算，使用容器的 PTS；B 帧下 PTS 不单调。
 * sample_at_ms 返回目标时刻之前最近的展示帧，seek 还需回溯到 sync sample。
 */
unsigned int srgnvdec_stream_sample_at_ms(const struct srgnvdec_stream *stream,
					  uint32_t ms);
uint32_t srgnvdec_stream_sample_ms(const struct srgnvdec_stream *stream,
				   unsigned int sample_index);
uint32_t srgnvdec_stream_duration_ms(const struct srgnvdec_stream *stream);
int64_t srgnvdec_stream_sample_pts_us(const struct srgnvdec_stream *stream,
				    unsigned int sample_index);
/* 关键帧落点:从 sample_index 往前找最近的 sync sample(含自身)。 */
unsigned int
srgnvdec_stream_sync_sample_at_or_before(const struct srgnvdec_stream *stream,
					unsigned int sample_index);

/* 无 capture 槽时反复调用 wait_fn；回调返回负值会以 AGAIN 中止本次等待。 */
int srgnvdec_stream_decode_sample(struct srgnvdec_stream *stream,
				  unsigned int sample_index,
				  srgnvdec_stream_wait_fn wait_fn,
				  void *wait_arg);
int srgnvdec_stream_next_output(struct srgnvdec_stream *stream, bool flush);

int srgnvdec_stream_attach_pp(struct srgnvdec_stream *stream,
			      const struct vdec_transform *transform,
			      unsigned int output_buffers);
struct vdec_frame *srgnvdec_stream_frame_acquire(struct srgnvdec_stream *stream,
						 int dpb_slot);
void srgnvdec_stream_frame_release(struct srgnvdec_stream *stream,
				   struct vdec_frame *frame);

unsigned int srgnvdec_stream_output_count(const struct srgnvdec_stream *stream);
int srgnvdec_stream_output_dmabuf(const struct srgnvdec_stream *stream,
				  unsigned int index);
void srgnvdec_stream_output_geom(const struct srgnvdec_stream *stream,
				 struct vdec_out_geom *geom);
bool srgnvdec_stream_pp_enabled(const struct srgnvdec_stream *stream);

#endif
