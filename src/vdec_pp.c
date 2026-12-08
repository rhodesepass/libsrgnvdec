/*
 * PP 管线编排 + 借帧模型。见 vdec_pp.h。
 *
 * 两趟拆分:cedrus-rotate 的"单镜像 + 90/270"是未验证的硬件操作码,驱动
 * 直接拒——这种组合拆成 pass1(纯旋转,输出池 1 格,同步转完立刻被下一趟
 * 吃掉)→ pass2(纯镜像,输出池 out_count 格)。先转后镜正好是变换的定义序。
 * SRGNVDEC_ROT_FORCE_2PASS=1 可在单趟后端上强制两趟(编排逻辑的等价性测试)。
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vdec_pp.h"
#include "vdec_v4l2.h"

void vdec_transform_normalize(struct vdec_transform *t)
{
	t->rot %= 360;
	if (t->hflip && t->vflip) {
		t->rot = (t->rot + 180) % 360;
		t->hflip = false;
		t->vflip = false;
	}
}

bool vdec_transform_is_identity(const struct vdec_transform *t)
{
	return t->rot % 360 == 0 && !t->hflip && !t->vflip;
}

void vdec_transform_size(const struct vdec_transform *t,
			 unsigned int w, unsigned int h,
			 unsigned int *out_w, unsigned int *out_h)
{
	if (t->rot % 180 == 90) {
		*out_w = h;
		*out_h = w;
	} else {
		*out_w = w;
		*out_h = h;
	}
}

#if SRGNVDEC_HAVE_PP
/*
 * 内容窗口:内容以 (0,0,src_w,src_h) 躺在 in_w×in_h 的输入 buffer 里
 * (padding 只可能在右/下),整个 buffer 过一遍变换后内容落在哪。
 * 像素映射(顺时针):90: (x,y)→(H-1-y, x);180: (x,y)→(W-1-x, H-1-y);
 * 270: (x,y)→(y, W-1-x)。镜像随后作用在输出坐标系。
 */
static void pp_content_rect(const struct vdec_transform *t,
			    unsigned int in_w, unsigned int in_h,
			    unsigned int src_w, unsigned int src_h,
			    unsigned int *rx, unsigned int *ry,
			    unsigned int *rw, unsigned int *rh)
{
	unsigned int bw = in_w, bh = in_h;	/* 变换后 buffer 尺寸 */
	unsigned int x = 0, y = 0, w = src_w, h = src_h;

	switch (t->rot) {
	case 90:
		bw = in_h;
		bh = in_w;
		x = in_h - src_h;
		w = src_h;
		h = src_w;
		break;
	case 180:
		x = in_w - src_w;
		y = in_h - src_h;
		break;
	case 270:
		bw = in_h;
		bh = in_w;
		y = in_w - src_w;
		w = src_h;
		h = src_w;
		break;
	}
	if (t->hflip)
		x = bw - x - w;
	if (t->vflip)
		y = bh - y - h;
	*rx = x;
	*ry = y;
	*rw = w;
	*rh = h;
}
#endif /* SRGNVDEC_HAVE_PP */

#define PP_ALIGN(x, a) (((x) + (a) - 1) & ~((a) - 1))

int vdec_pp_attach(struct vdec_ctx *v, const struct vdec_transform *t,
		   unsigned int src_w, unsigned int src_h,
		   unsigned int out_count, const struct vdec_dpb_ops *ops)
{
	struct vdec_pp *pp = &v->pp;
	struct vdec_transform nt = *t;
	unsigned int i;

	if (pp->attached || !ops || !ops->lock || !ops->unlock)
		return -1;

	vdec_transform_normalize(&nt);
	pp->t = nt;
	pp->ops = *ops;

	if (vdec_transform_is_identity(&nt)) {
		/* 直通:帧就是解码 CAPTURE 池,几何原样,rect = 可见区 */
		for (i = 0; i < v->cap_count && i < VDEC_PP_MAX_FRAMES; i++) {
			struct vdec_frame *f = &pp->frames[i];

			f->slot = (int)i;
			f->dmabuf_fd = v->cap[i].dmabuf_fd;
			f->map = v->cap[i].map;
			f->width = v->cap_width;
			f->height = v->cap_height;
			f->bytesperline = v->cap_bytesperline;
			f->sizeimage = v->cap_sizeimage;
			f->uv_offset = v->cap_uv_offset;
			f->rect_x = 0;
			f->rect_y = 0;
			f->rect_w = src_w ? src_w : v->cap_width;
			f->rect_h = src_h ? src_h : v->cap_height;
			f->in_use = false;
			f->from_pp = false;
		}
		pp->enabled = false;
		pp->attached = true;
		return 0;
	}

#if !SRGNVDEC_HAVE_PP
	(void)out_count;
	fprintf(stderr, "vdec_pp: 库未编入 PP(SRGNVDEC_WITH_PP=OFF)\n");
	return -1;
#else
	{
		char path[32];
		enum rot_backend backend;
		unsigned int in_w, in_h;
		struct rot_ctx *final;
		bool force_2pass;

		/* memset 出来的 rot_ctx fd 是 0:先置哨兵,error/detach 才安全 */
		pp->pass1.fd = -1;
		pp->pass2.fd = -1;

		if (out_count == 0 || out_count > ROT_MAX_CAP_BUFS)
			return -1;
		if (rot_find_device(path, sizeof(path), &backend) < 0)
			return -1;

		/*
		 * 输入尺寸决策:旋转后端为输入宽算出的行距必须等于解码侧的
		 * 行距,否则逐行读取错位。
		 *   CEDRUS(ST12): 传可见尺寸,ALIGN(src_w,32) 恰为解码 bpl
		 *     时成立(素材满足);不成立 rot_open 的校验会拦。
		 *   SUN8I(NV12): 行距对齐 16 比解码的 32 细,可见宽算不出
		 *     解码 bpl 时把输入宽提升到 bpl(padding 列随帧变换,
		 *     内容落点由 rect 回报);高度同理要凑出解码的 uv 偏移。
		 */
		in_w = src_w;
		in_h = src_h;
		if (backend == ROT_BACKEND_SUN8I) {
			if (PP_ALIGN(src_w, 16) != v->cap_bytesperline)
				in_w = v->cap_bytesperline;
			if (v->cap_bytesperline * PP_ALIGN(src_h, 2) !=
			    v->cap_uv_offset)
				in_h = v->cap_uv_offset / v->cap_bytesperline;
		}

		/* 强制两趟时 pass1/pass2 之一可能退化成纯拷贝,等价性照测 */
		force_2pass = getenv("SRGNVDEC_ROT_FORCE_2PASS") != NULL;
		pp->two_pass = force_2pass ||
			       !rot_can_combine(backend, nt.rot, nt.hflip,
						nt.vflip);

		if (pp->two_pass) {
			struct vdec_transform mirror = {
				.rot = 0, .hflip = nt.hflip, .vflip = nt.vflip,
			};

			if (rot_open(&pp->pass1, path, backend, in_w, in_h,
				     v->cap_bytesperline, v->cap_uv_offset,
				     v->cap_count, 1, nt.rot, false,
				     false) < 0)
				goto error;
			if (rot_open(&pp->pass2, path, backend,
				     pp->pass1.cap_width, pp->pass1.cap_height,
				     pp->pass1.cap_bytesperline,
				     pp->pass1.cap_uv_offset, 1, out_count,
				     mirror.rot, mirror.hflip,
				     mirror.vflip) < 0)
				goto error;
		} else {
			if (rot_open(&pp->pass2, path, backend, in_w, in_h,
				     v->cap_bytesperline, v->cap_uv_offset,
				     v->cap_count, out_count, nt.rot,
				     nt.hflip, nt.vflip) < 0)
				goto error;
		}
		final = &pp->pass2;

		/* 变换后 buffer 尺寸必须与末级 capture 一致,rect 才成立 */
		{
			unsigned int bw, bh;

			vdec_transform_size(&nt, in_w, in_h, &bw, &bh);
			if (bw != final->cap_width || bh != final->cap_height) {
				fprintf(stderr,
					"vdec_pp: cap %ux%u != 预期 %ux%u\n",
					final->cap_width, final->cap_height,
					bw, bh);
				goto error;
			}
		}

		for (i = 0; i < out_count && i < VDEC_PP_MAX_FRAMES; i++) {
			struct vdec_frame *f = &pp->frames[i];

			f->slot = (int)i;
			f->dmabuf_fd = final->cap[i].dmabuf_fd;
			f->map = final->cap[i].map;
			f->width = final->cap_width;
			f->height = final->cap_height;
			f->bytesperline = final->cap_bytesperline;
			f->sizeimage = final->cap_sizeimage;
			f->uv_offset = final->cap_uv_offset;
			pp_content_rect(&nt, in_w, in_h, src_w, src_h,
					&f->rect_x, &f->rect_y, &f->rect_w,
					&f->rect_h);
			f->in_use = false;
			f->from_pp = true;
		}

		pp->out_count = out_count;
		pp->free_mask = (out_count >= 32) ? 0xffffffffu :
						    ((1u << out_count) - 1);
		pp->enabled = true;
		pp->attached = true;
		return 0;

error:
		rot_close(&pp->pass1);
		rot_close(&pp->pass2);
		memset(pp, 0, sizeof(*pp));
		return -1;
	}
#endif /* SRGNVDEC_HAVE_PP */
}

void vdec_pp_detach(struct vdec_ctx *v)
{
	struct vdec_pp *pp = &v->pp;

	if (!pp->attached)
		return;
#if SRGNVDEC_HAVE_PP
	if (pp->enabled) {
		rot_close(&pp->pass1);
		rot_close(&pp->pass2);
	}
#endif
	memset(pp, 0, sizeof(*pp));
}

struct vdec_frame *vdec_frame_acquire(struct vdec_ctx *v, int dpb_slot)
{
	struct vdec_pp *pp = &v->pp;
	struct vdec_frame *f;

	if (!pp->attached || dpb_slot < 0 ||
	    (unsigned int)dpb_slot >= v->cap_count) {
		errno = EINVAL;
		return NULL;
	}

	if (!pp->enabled) {
		f = &pp->frames[dpb_slot];
		if (f->in_use) {
			errno = EBUSY;
			return NULL;
		}
		pp->ops.lock(pp->ops.arg, dpb_slot);
		f->in_use = true;
		return f;
	}

#if SRGNVDEC_HAVE_PP
	{
		unsigned int k;

		if (!pp->free_mask) {
			errno = EAGAIN;
			return NULL;
		}
		for (k = 0; !(pp->free_mask & (1u << k)); k++)
			;

		if (pp->two_pass) {
			if (rot_process(&pp->pass1,
					v->cap[dpb_slot].dmabuf_fd,
					(unsigned int)dpb_slot, 0) < 0 ||
			    rot_process(&pp->pass2, pp->pass1.cap[0].dmabuf_fd,
					0, k) < 0) {
				errno = EIO;
				return NULL;
			}
		} else {
			if (rot_process(&pp->pass2,
					v->cap[dpb_slot].dmabuf_fd,
					(unsigned int)dpb_slot, k) < 0) {
				errno = EIO;
				return NULL;
			}
		}

		/*
		 * m2m 已同步读完解码帧,解码槽位即刻归还 DPB:lock+unlock
		 * 的净效果 = mark_displayed + 触发回收(两个 DPB 的
		 * set_on_screen(false) 都会走 reclaim)。
		 */
		pp->ops.lock(pp->ops.arg, dpb_slot);
		pp->ops.unlock(pp->ops.arg, dpb_slot);

		pp->free_mask &= ~(1u << k);
		f = &pp->frames[k];
		f->in_use = true;
		return f;
	}
#else
	errno = EINVAL;
	return NULL;
#endif
}

void vdec_frame_release(struct vdec_ctx *v, struct vdec_frame *f)
{
	struct vdec_pp *pp = &v->pp;

	if (!f)
		return;
	if (!f->in_use) {
		fprintf(stderr, "vdec_pp: 重复归还 slot %d\n", f->slot);
		return;
	}
	f->in_use = false;
	if (f->from_pp)
		pp->free_mask |= 1u << (unsigned int)f->slot;
	else
		pp->ops.unlock(pp->ops.arg, f->slot);
}

unsigned int vdec_out_count(const struct vdec_ctx *v)
{
	return v->pp.enabled ? v->pp.out_count : v->cap_count;
}

int vdec_out_dmabuf(const struct vdec_ctx *v, unsigned int i)
{
	if (i >= vdec_out_count(v))
		return -1;
	return v->pp.enabled ? v->pp.frames[i].dmabuf_fd :
			       v->cap[i].dmabuf_fd;
}

void vdec_out_geom(const struct vdec_ctx *v, struct vdec_out_geom *g)
{
	const struct vdec_pp *pp = &v->pp;

	if (pp->attached) {
		const struct vdec_frame *f = &pp->frames[0];

		g->width = f->width;
		g->height = f->height;
		g->bytesperline = f->bytesperline;
		g->sizeimage = f->sizeimage;
		g->uv_offset = f->uv_offset;
		g->rect_x = f->rect_x;
		g->rect_y = f->rect_y;
		g->rect_w = f->rect_w;
		g->rect_h = f->rect_h;
		return;
	}
	/* 未 attach:解码池原始几何(兼容不走借帧模型的调用方) */
	g->width = v->cap_width;
	g->height = v->cap_height;
	g->bytesperline = v->cap_bytesperline;
	g->sizeimage = v->cap_sizeimage;
	g->uv_offset = v->cap_uv_offset;
	g->rect_x = 0;
	g->rect_y = 0;
	g->rect_w = v->cap_width;
	g->rect_h = v->cap_height;
}
