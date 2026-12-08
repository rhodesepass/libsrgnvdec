/*
 * 解码输出的后处理(旋转/镜像)管线 + 借帧模型。
 *
 * 调用方在 vdec_open 之后声明一次变换(vdec_pp_attach),之后统一用
 * vdec_frame_acquire / vdec_frame_release 借还可显示帧——变换是 identity
 * 还是真旋转、单趟还是两趟,对调用方长同一个样。显示保持的**时机**仍归
 * 调用方:什么时候 release 由显示侧回流决定,库内不等待、不内置押帧深度。
 *
 * DPB(参考帧管理)是解析层的所有物,库经 vdec_dpb_ops 这张小函数表回调,
 * 类似中断向量表:acquire/release 在正确的时刻替调用方触发
 * set_on_screen / mark_displayed,调用方不再直接碰这两个函数。
 */

#ifndef _SRGNVDEC_VDEC_PP_H_
#define _SRGNVDEC_VDEC_PP_H_

#include <stdbool.h>
#include <stdint.h>

#include "rot_v4l2.h"

struct vdec_ctx;

/* 语义:先顺时针旋转 rot 度,再在输出坐标系里镜像 */
struct vdec_transform {
	unsigned int rot;	/* 0 / 90 / 180 / 270,顺时针 */
	bool hflip;
	bool vflip;
};

/* hflip&&vflip 等价于再转 180:归一化后最多剩一个镜像位 */
void vdec_transform_normalize(struct vdec_transform *t);
bool vdec_transform_is_identity(const struct vdec_transform *t);
/* 变换后的内容尺寸(90/270 对调 w/h),调用方拿去算显示几何 */
void vdec_transform_size(const struct vdec_transform *t,
			 unsigned int w, unsigned int h,
			 unsigned int *out_w, unsigned int *out_h);

struct vdec_dpb_ops {
	/* set_on_screen(slot, true) + mark_displayed(slot) */
	void (*lock)(void *arg, int slot);
	/* set_on_screen(slot, false) */
	void (*unlock)(void *arg, int slot);
	void *arg;
};

struct vdec_frame {
	int64_t pts_us;
	int64_t duration_us;
	int slot;		/* 活动池下标(== FB 表下标) */
	int dmabuf_fd;
	void *map;		/* dump/调试用 */
	unsigned int width, height;	/* buffer 尺寸(90/270 已对调) */
	unsigned int bytesperline;
	unsigned int sizeimage;
	unsigned int uv_offset;
	/*
	 * 有效内容窗口。旋转后端的行距对齐可能比解码侧细(sun8i 16 vs 解码
	 * 32),这时输入按解码行距整行喂进去,padding 列随帧参与变换——落到
	 * 输出的哪一边由变换决定,显示侧按 rect 裁窗。无 padding 时恒为
	 * (0, 0, 可见宽, 可见高)。
	 */
	unsigned int rect_x, rect_y, rect_w, rect_h;

	/* 内部字段 */
	bool in_use;
	bool from_pp;
};

#define VDEC_PP_MAX_FRAMES 32	/* == VDEC_MAX_CAP_BUFS */

struct vdec_pp {
	bool attached;
	bool enabled;		/* false = identity 直通 */
	bool two_pass;
	struct vdec_transform t;	/* 归一化后 */
	struct vdec_dpb_ops ops;

	struct rot_ctx pass1;	/* 仅两趟:纯旋转,输出池 1 格 */
	struct rot_ctx pass2;	/* 单趟=完整变换;两趟=纯镜像 */
	uint32_t free_mask;	/* PP 输出池空闲位图 */
	unsigned int out_count;

	struct vdec_frame frames[VDEC_PP_MAX_FRAMES];
};

/*
 * 声明变换并建好管线。vdec_open 之后、首个 vdec_frame_acquire 之前调一次。
 * src_w/src_h = 可见尺寸(SPS crop 后),ops 必填(identity 也走它)。
 * identity → 零成本直通,PP 未编入的库同样成功;非 identity 且库无 PP /
 * 找不到旋转设备 / 布局校验失败 → -1。
 */
int vdec_pp_attach(struct vdec_ctx *v, const struct vdec_transform *t,
		   unsigned int src_w, unsigned int src_h,
		   unsigned int out_count, const struct vdec_dpb_ops *ops);
/* 幂等;vdec_close 会自动先调(rot 的输入队列持有解码 dmabuf 的引用) */
void vdec_pp_detach(struct vdec_ctx *v);

/*
 * 把 DPB 吐出的解码槽位变成可显示帧。PP 开:经 1-2 趟旋转,解码槽位即刻
 * 归还 DPB,返回 PP 池的帧;PP 关:锁住解码槽位原样返回。
 * NULL + errno:EAGAIN = 输出池竭(调用方回收 item 后重试);EIO = 硬件失败
 * (按解码错误处理);EBUSY = 槽位重复借出(调用方 bug)。
 */
struct vdec_frame *vdec_frame_acquire(struct vdec_ctx *v, int dpb_slot);
void vdec_frame_release(struct vdec_ctx *v, struct vdec_frame *f);

/* FB 导入用:活动池(PP 开=旋转输出池,关=解码 CAPTURE 池)的枚举与几何 */
unsigned int vdec_out_count(const struct vdec_ctx *v);
int vdec_out_dmabuf(const struct vdec_ctx *v, unsigned int i);

struct vdec_out_geom {
	unsigned int width, height;
	unsigned int bytesperline;
	unsigned int sizeimage;
	unsigned int uv_offset;
	unsigned int rect_x, rect_y, rect_w, rect_h;
};
void vdec_out_geom(const struct vdec_ctx *v, struct vdec_out_geom *g);

#endif /* _SRGNVDEC_VDEC_PP_H_ */
