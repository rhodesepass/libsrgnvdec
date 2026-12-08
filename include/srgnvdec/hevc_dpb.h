/*
 * H.265 decoded picture buffer：RPS 驱动的参考管理 + 参考列表构造 + 显示重排。
 *
 * 和 H.264 那套(滑窗 + MMCO 增量维护)不是一回事，别照着改：
 *
 *   H.264 —— 每帧告诉你"新增/移除哪个参考"，DPB 是增量演化的。
 *   H.265 —— 每帧的 slice header 直接给出**这一刻完整的参考图像集**(RPS)。
 *             不在 RPS 里的图像当场就不再是参考。所以每帧都是重新分组，
 *             而不是打补丁。
 *
 * 每帧按 8.3.2 把 DPB 里的图像分成五组：
 *   StCurrBefore / StCurrAfter —— 短期，当前帧要用，POC 分别小于/大于当前
 *   StFoll                     —— 短期，当前帧不用但后面还要用
 *   LtCurr / LtFoll            —— 长期，同理
 * 一个都不沾的图像失去参考身份，槽位在离屏后即可回收。
 *
 * 槽位约定同 H.264 侧：每张图占一个 V4L2 CAPTURE buffer，slot == 池下标。
 */

#ifndef _SRGNVDEC_HEVC_DPB_H_
#define _SRGNVDEC_HEVC_DPB_H_

#include <stdbool.h>
#include <stdint.h>

#include "hevc_parser.h"

#define HEVC_DPB_MAX_SLOTS	32
/* V4L2 控制里的 DPB 表容量 == V4L2_HEVC_DPB_ENTRIES_NUM_MAX */
#define HEVC_DPB_MAX_ENTRIES	16

struct hevc_dpb_pic {
	bool		used;		/* 占着一个 v4l2 槽位 */
	int		slot;		/* == pics[] 下标 == v4l2 buffer index */
	uint64_t	ts;		/* 解码时用的 OUTPUT 时间戳，驱动据此反查 */

	int32_t		poc;
	bool		is_ref;		/* 仍是参考(短期或长期) */
	bool		long_term;
	bool		needed_for_output;	/* 解出来了但还没显示 */
	bool		on_screen;		/* 已交给显示路径 */
};

/* 一帧的参考分组结果，转成控制集时直接用 */
struct hevc_ref_sets {
	uint8_t	n_st_before, n_st_after, n_lt;
	uint8_t	st_before[HEVC_DPB_MAX_ENTRIES];	/* 存 dpb 数组下标 */
	uint8_t	st_after[HEVC_DPB_MAX_ENTRIES];
	uint8_t	lt[HEVC_DPB_MAX_ENTRIES];
};

/* 交给控制集的 DPB 表项(中立描述) */
struct hevc_dpb_entry {
	uint64_t	ts;
	int32_t		poc;
	bool		long_term;
};

struct hevc_dpb {
	struct hevc_dpb_pic pics[HEVC_DPB_MAX_SLOTS];
	int		capacity;	/* v4l2 buffer 数 */
	int		max_dec_pic_buffering;
	int		reorder_depth;	/* sps_max_num_reorder_pics */

	uint64_t	ts_counter;
	int		cur;		/* 正在解的那张的槽位，-1 = 无 */

	/* 本帧的分组结果 + 交出去的 DPB 表，begin_frame 填 */
	struct hevc_dpb_entry entries[HEVC_DPB_MAX_ENTRIES];
	uint8_t		n_entries;
	struct hevc_ref_sets sets;

	/* 本帧的参考列表，元素是 entries[] 下标 */
	uint8_t		ref_list0[HEVC_DPB_MAX_ENTRIES];
	uint8_t		ref_list1[HEVC_DPB_MAX_ENTRIES];
	uint8_t		n_ref_list0, n_ref_list1;
};

void hevc_dpb_init(struct hevc_dpb *d, int capacity,
		   int max_dec_pic_buffering, int reorder_depth);

/*
 * 丢掉全部图像状态，保留 init 时的几何。给 seek 用：复位后喂进来的第一帧必须是
 * IRAP，参考集从零重建。
 *
 * keep_on_screen 是仍在显示路径手里的槽位位图。这些槽位必须在新表里继续占位，
 * 否则解码会写花正在扫描的 buffer；占位要写 used —— find_free_slot 看的是它，
 * 光写 on_screen 挡不住。槽位仍由显示回流时的 set_on_screen(slot, false) 收走。
 *
 * ts_counter 是刻意续着走的：驱动按 OUTPUT 时间戳反查参考帧
 * (vb2_find_timestamp)，而复位后没重新入队的 CAPTURE buffer 上还带着旧戳，
 * 计数归零会发出与之相撞的时间戳。
 */
void hevc_dpb_reset(struct hevc_dpb *d, uint32_t keep_on_screen);

/*
 * 开一帧：按 slice header 的 RPS 重新分组(8.3.2)、构造参考列表(8.3.4)、
 * 组装交给控制集的 DPB 表，然后给当前帧分配槽位和时间戳。
 * 返回槽位 (>=0)，或 -1(无空闲槽)。
 */
int hevc_dpb_begin_frame(struct hevc_dpb *d, const struct hevc_slice_hdr *h,
			 uint64_t *ts_out);

/* 解码成功后收尾：当前帧进 DPB(IRAP 的 no_output_of_prior_pics 在此生效)。 */
void hevc_dpb_end_frame(struct hevc_dpb *d, const struct hevc_slice_hdr *h);

/* 解码失败：放弃当前帧，退还槽位。 */
void hevc_dpb_abort_frame(struct hevc_dpb *d);

/* 下一张该显示的(POC 序)。flush 时不管重排深度一路排空。-1 = 还没轮到。 */
int hevc_dpb_next_output(struct hevc_dpb *d, bool flush);

/* 标记某槽位已显示；若也不再是参考且已离屏，槽位即回收。 */
void hevc_dpb_mark_displayed(struct hevc_dpb *d, int slot);

/* 在屏保持：交给显示路径的槽位在离屏前不得复用，即使它已不是参考。 */
void hevc_dpb_set_on_screen(struct hevc_dpb *d, int slot, bool on);

#endif /* _SRGNVDEC_HEVC_DPB_H_ */
