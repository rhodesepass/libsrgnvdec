/*
 * 统一 V4L2 rotate m2m 会话(cedrus-rotate / sun8i-rotate)。见 rot_v4l2.h。
 */

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <linux/videodev2.h>

#include "rot_v4l2.h"

#ifndef V4L2_PIX_FMT_SUNXI_TILED_NV12
#define V4L2_PIX_FMT_SUNXI_TILED_NV12 v4l2_fourcc('S', 'T', '1', '2')
#endif

/* 像素格式跟解码 CAPTURE 走同一个开关:两端布局必须一致才能零拷贝 */
#if SRGNVDEC_UAPI_PRESTABLE
#define ROT_PIXFMT V4L2_PIX_FMT_SUNXI_TILED_NV12
#else
#define ROT_PIXFMT V4L2_PIX_FMT_NV12
#endif

#define ROT_ALIGN(x, a) (((x) + (a) - 1) & ~((a) - 1))

static const struct {
	const char *card;
	enum rot_backend backend;
} rot_devs[] = {
	{ "cedrus-rotate", ROT_BACKEND_CEDRUS },
	{ "sun8i-rotate", ROT_BACKEND_SUN8I },
};

int rot_find_device(char *path, unsigned int path_len,
		    enum rot_backend *backend)
{
	char p[32];
	unsigned int i, d;
	int fd;

	for (i = 0; i < 16; i++) {
		struct v4l2_capability cap;

		snprintf(p, sizeof(p), "/dev/video%u", i);
		fd = open(p, O_RDWR);
		if (fd < 0)
			continue;

		memset(&cap, 0, sizeof(cap));
		if (ioctl(fd, VIDIOC_QUERYCAP, &cap) == 0) {
			for (d = 0; d < sizeof(rot_devs) / sizeof(rot_devs[0]);
			     d++) {
				if (strcmp((const char *)cap.card,
					   rot_devs[d].card) != 0)
					continue;
				snprintf(path, path_len, "%s", p);
				*backend = rot_devs[d].backend;
				close(fd);
				return 0;
			}
		}
		close(fd);
	}

	fprintf(stderr, "rot: no rotate device found\n");
	return -1;
}

bool rot_can_combine(enum rot_backend backend, unsigned int rotate,
		     bool hflip, bool vflip)
{
	if (backend == ROT_BACKEND_SUN8I)
		return true;
	/* CEDRUS:单镜像 + 90/270 是未验证的硬件 op6/7,驱动 -EINVAL */
	if (hflip || vflip)
		return rotate == 0 || rotate == 180;
	return true;
}

static int rot_set_ctrl(int fd, unsigned int id, int value, bool required)
{
	struct v4l2_control ctrl = { .id = id, .value = value };

	if (ioctl(fd, VIDIOC_S_CTRL, &ctrl) < 0) {
		if (required)
			fprintf(stderr, "rot: S_CTRL %08x=%d: %s\n", id, value,
				strerror(errno));
		return -1;
	}
	return 0;
}

static int rot_set_fmt(int fd, unsigned int type, unsigned int w,
		       unsigned int h, struct v4l2_format *out)
{
	struct v4l2_format fmt;

	memset(&fmt, 0, sizeof(fmt));
	fmt.type = type;
	fmt.fmt.pix.width = w;
	fmt.fmt.pix.height = h;
	fmt.fmt.pix.pixelformat = ROT_PIXFMT;
	fmt.fmt.pix.field = V4L2_FIELD_NONE;

	if (ioctl(fd, VIDIOC_S_FMT, &fmt) < 0) {
		fprintf(stderr, "rot: S_FMT type %u: %s\n", type,
			strerror(errno));
		return -1;
	}
	if (fmt.fmt.pix.pixelformat != ROT_PIXFMT) {
		/* 驱动静默换格式 = 后端和库的 uapi 配置对不上 */
		fprintf(stderr, "rot: pixfmt %08x rejected (got %08x)\n",
			ROT_PIXFMT, fmt.fmt.pix.pixelformat);
		return -1;
	}
	if (out)
		*out = fmt;
	return 0;
}

static int rot_reqbufs(int fd, unsigned int type, unsigned int mem,
		       unsigned int count)
{
	struct v4l2_requestbuffers req;

	memset(&req, 0, sizeof(req));
	req.type = type;
	req.memory = mem;
	req.count = count;

	if (ioctl(fd, VIDIOC_REQBUFS, &req) < 0) {
		fprintf(stderr, "rot: REQBUFS type %u: %s\n", type,
			strerror(errno));
		return -1;
	}
	/* 内存吃紧时 vb2 允许部分分配且返回成功,回填实际数——不够就是不够 */
	if (count && req.count < count) {
		fprintf(stderr, "rot: REQBUFS type %u got %u < %u\n", type,
			req.count, count);
		rot_reqbufs(fd, type, mem, 0);
		return -1;
	}
	return 0;
}

static int rot_stream(int fd, unsigned int type, bool on)
{
	enum v4l2_buf_type t = type;

	if (ioctl(fd, on ? VIDIOC_STREAMON : VIDIOC_STREAMOFF, &t) < 0) {
		fprintf(stderr, "rot: %s type %u: %s\n",
			on ? "STREAMON" : "STREAMOFF", type, strerror(errno));
		return -1;
	}
	return 0;
}

/*
 * luma 平面大小(chroma 偏移)。cedrus-rotate 的平面布局按 32 对齐高铺,
 * 但 G_FMT 回填的 height 只有 16 对齐——必须自己按请求高重算,不能信回填值。
 * sun8i-rotate 是 linear 平面累加,回填高即真高。
 */
static unsigned int rot_uv_offset(enum rot_backend backend, unsigned int bpl,
				  unsigned int height)
{
	if (backend == ROT_BACKEND_CEDRUS)
		return bpl * ROT_ALIGN(height, 32);
	return bpl * height;
}

int rot_open(struct rot_ctx *r, const char *path, enum rot_backend backend,
	     unsigned int in_w, unsigned int in_h,
	     unsigned int expect_in_bpl, unsigned int expect_in_uv_off,
	     unsigned int in_count, unsigned int out_count,
	     unsigned int rotate, bool hflip, bool vflip)
{
	struct v4l2_format ofmt, cfmt;
	unsigned int cw = in_w, ch = in_h;
	unsigned int in_uv_off;
	unsigned int i;

	memset(r, 0, sizeof(*r));
	r->fd = -1;
	for (i = 0; i < ROT_MAX_CAP_BUFS; i++)
		r->cap[i].dmabuf_fd = -1;

	if (out_count == 0 || out_count > ROT_MAX_CAP_BUFS || in_count == 0)
		return -1;
	if (!rot_can_combine(backend, rotate, hflip, vflip)) {
		fprintf(stderr, "rot: backend %d can't combine rot%u%s%s\n",
			backend, rotate, hflip ? "+hflip" : "",
			vflip ? "+vflip" : "");
		return -1;
	}

	r->backend = backend;
	r->fd = open(path, O_RDWR);
	if (r->fd < 0) {
		fprintf(stderr, "rot: open %s: %s\n", path, strerror(errno));
		return -1;
	}

	if (rotate == 90 || rotate == 270) {
		cw = in_h;
		ch = in_w;
	}
	if (rot_set_fmt(r->fd, V4L2_BUF_TYPE_VIDEO_OUTPUT, in_w, in_h,
			&ofmt) < 0)
		goto error;
	if (rot_set_fmt(r->fd, V4L2_BUF_TYPE_VIDEO_CAPTURE, cw, ch, NULL) < 0)
		goto error;

	r->in_width = ofmt.fmt.pix.width;
	r->in_height = ofmt.fmt.pix.height;
	r->in_bytesperline = ofmt.fmt.pix.bytesperline;
	r->in_sizeimage = ofmt.fmt.pix.sizeimage;

	/* 输入布局与喂进来的 dmabuf 对不上就必花屏,拦在 open */
	in_uv_off = rot_uv_offset(backend, r->in_bytesperline, r->in_height);
	if (expect_in_bpl && r->in_bytesperline != expect_in_bpl) {
		fprintf(stderr, "rot: in bpl %u != expected %u (w=%u)\n",
			r->in_bytesperline, expect_in_bpl, in_w);
		goto error;
	}
	if (expect_in_uv_off && in_uv_off != expect_in_uv_off) {
		fprintf(stderr, "rot: in uv_off %u != expected %u (h=%u)\n",
			in_uv_off, expect_in_uv_off, in_h);
		goto error;
	}

	/*
	 * ctrl 状态是 per-fd 跨会话保持的:先把镜像位清零再设实值,否则上一
	 * 会话残留的 flip 会让这次的 S_CTRL(ROTATE=90) 被组合校验顶掉。
	 * 清零本身失败可忽略(新 fd 本来就是 0)。
	 */
	rot_set_ctrl(r->fd, V4L2_CID_HFLIP, 0, false);
	rot_set_ctrl(r->fd, V4L2_CID_VFLIP, 0, false);
	if (rot_set_ctrl(r->fd, V4L2_CID_ROTATE, (int)rotate, true) < 0)
		goto error;
	if (hflip && rot_set_ctrl(r->fd, V4L2_CID_HFLIP, 1, true) < 0)
		goto error;
	if (vflip && rot_set_ctrl(r->fd, V4L2_CID_VFLIP, 1, true) < 0)
		goto error;

	/*
	 * CAPTURE 权威几何必须在 S_CTRL 之后 G_FMT 读:sun8i-rotate 的
	 * S_CTRL(ROTATE) 会重算 capture 格式,S_FMT 时的回填值已过期。
	 * (这个顺序同时满足它"角度必须设在 CAPTURE REQBUFS 之前"的约束。)
	 */
	memset(&cfmt, 0, sizeof(cfmt));
	cfmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	if (ioctl(r->fd, VIDIOC_G_FMT, &cfmt) < 0) {
		fprintf(stderr, "rot: G_FMT cap: %s\n", strerror(errno));
		goto error;
	}
	if (cfmt.fmt.pix.width < cw || cfmt.fmt.pix.height < ch) {
		fprintf(stderr, "rot: cap %ux%u < requested %ux%u\n",
			cfmt.fmt.pix.width, cfmt.fmt.pix.height, cw, ch);
		goto error;
	}
	r->cap_width = cfmt.fmt.pix.width;
	r->cap_height = cfmt.fmt.pix.height;
	r->cap_bytesperline = cfmt.fmt.pix.bytesperline;
	r->cap_sizeimage = cfmt.fmt.pix.sizeimage;
	/* CEDRUS 按请求高算(回填高不可信,见 rot_uv_offset);SUN8I 用回填高 */
	r->cap_uv_offset = rot_uv_offset(backend, r->cap_bytesperline,
					 backend == ROT_BACKEND_CEDRUS ?
						 ch : r->cap_height);

	if (rot_reqbufs(r->fd, V4L2_BUF_TYPE_VIDEO_OUTPUT,
			V4L2_MEMORY_DMABUF, in_count) < 0)
		goto error;
	r->in_count = in_count;

	if (rot_reqbufs(r->fd, V4L2_BUF_TYPE_VIDEO_CAPTURE,
			V4L2_MEMORY_MMAP, out_count) < 0)
		goto error;
	r->cap_count = out_count;

	for (i = 0; i < out_count; i++) {
		struct v4l2_buffer buf;
		struct v4l2_exportbuffer exp;

		memset(&buf, 0, sizeof(buf));
		buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
		buf.memory = V4L2_MEMORY_MMAP;
		buf.index = i;
		if (ioctl(r->fd, VIDIOC_QUERYBUF, &buf) < 0) {
			fprintf(stderr, "rot: QUERYBUF %u: %s\n", i,
				strerror(errno));
			goto error;
		}

		r->cap[i].map = mmap(NULL, buf.length, PROT_READ | PROT_WRITE,
				     MAP_SHARED, r->fd, buf.m.offset);
		if (r->cap[i].map == MAP_FAILED) {
			r->cap[i].map = NULL;
			fprintf(stderr, "rot: mmap cap %u: %s\n", i,
				strerror(errno));
			goto error;
		}
		r->cap[i].length = buf.length;

		memset(&exp, 0, sizeof(exp));
		exp.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
		exp.index = i;
		exp.flags = O_RDONLY;
		if (ioctl(r->fd, VIDIOC_EXPBUF, &exp) < 0) {
			fprintf(stderr, "rot: EXPBUF cap %u: %s\n", i,
				strerror(errno));
			goto error;
		}
		r->cap[i].dmabuf_fd = exp.fd;
	}

	if (rot_stream(r->fd, V4L2_BUF_TYPE_VIDEO_OUTPUT, true) < 0)
		goto error;
	if (rot_stream(r->fd, V4L2_BUF_TYPE_VIDEO_CAPTURE, true) < 0)
		goto error;
	r->streaming = true;

	return 0;

error:
	rot_close(r);
	return -1;
}

int rot_process(struct rot_ctx *r, int in_dmabuf_fd, unsigned int in_index,
		unsigned int out_index)
{
	struct v4l2_buffer buf;
	bool src_err = false, dst_err = false;

	if (in_index >= r->in_count || out_index >= r->cap_count)
		return -1;

	memset(&buf, 0, sizeof(buf));
	buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	buf.memory = V4L2_MEMORY_DMABUF;
	buf.index = in_index;
	buf.m.fd = in_dmabuf_fd;
	buf.bytesused = r->in_sizeimage;
	if (ioctl(r->fd, VIDIOC_QBUF, &buf) < 0) {
		fprintf(stderr, "rot: QBUF out: %s\n", strerror(errno));
		return -1;
	}

	memset(&buf, 0, sizeof(buf));
	buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	buf.memory = V4L2_MEMORY_MMAP;
	buf.index = out_index;
	if (ioctl(r->fd, VIDIOC_QBUF, &buf) < 0) {
		fprintf(stderr, "rot: QBUF cap: %s\n", strerror(errno));
		return -1;
	}

	/* 阻塞 DQBUF 两端(fd 阻塞打开) */
	memset(&buf, 0, sizeof(buf));
	buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	buf.memory = V4L2_MEMORY_MMAP;
	if (ioctl(r->fd, VIDIOC_DQBUF, &buf) < 0) {
		fprintf(stderr, "rot: DQBUF cap: %s\n", strerror(errno));
		return -1;
	}
	dst_err = !!(buf.flags & V4L2_BUF_FLAG_ERROR);

	memset(&buf, 0, sizeof(buf));
	buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	buf.memory = V4L2_MEMORY_DMABUF;
	if (ioctl(r->fd, VIDIOC_DQBUF, &buf) < 0) {
		fprintf(stderr, "rot: DQBUF out: %s\n", strerror(errno));
		return -1;
	}
	src_err = !!(buf.flags & V4L2_BUF_FLAG_ERROR);

	if (src_err || dst_err) {
		fprintf(stderr, "rot: rotate error%s%s\n",
			src_err ? " src" : "", dst_err ? " dst" : "");
		return -1;
	}

	return 0;
}

void rot_close(struct rot_ctx *r)
{
	unsigned int i;

	if (r->fd < 0)
		return;

	if (r->streaming) {
		rot_stream(r->fd, V4L2_BUF_TYPE_VIDEO_OUTPUT, false);
		rot_stream(r->fd, V4L2_BUF_TYPE_VIDEO_CAPTURE, false);
		r->streaming = false;
	}

	for (i = 0; i < r->cap_count; i++) {
		if (r->cap[i].map)
			munmap(r->cap[i].map, r->cap[i].length);
		if (r->cap[i].dmabuf_fd >= 0)
			close(r->cap[i].dmabuf_fd);
	}

	/* 释放 vb2 队列,让 CMA 归还(OUTPUT 端同时放掉对输入 dmabuf 的引用) */
	rot_reqbufs(r->fd, V4L2_BUF_TYPE_VIDEO_OUTPUT, V4L2_MEMORY_DMABUF, 0);
	rot_reqbufs(r->fd, V4L2_BUF_TYPE_VIDEO_CAPTURE, V4L2_MEMORY_MMAP, 0);
	close(r->fd);

	memset(r, 0, sizeof(*r));
	r->fd = -1;
}
