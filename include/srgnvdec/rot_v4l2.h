/*
 * 统一的 V4L2 rotate m2m 会话:同一套 API 包住两代旋转单元。
 *
 *   cedrus-rotate  F1C 的 VE SDROT。ST12 tiled 两端。硬件操作码是单值不是
 *                  flag:单镜像 + 90/270 是未验证的 op6/7,驱动 -EINVAL——
 *                  需要"转+镜"时由上层拆两趟(见 vdec_pp.c)。
 *   sun8i-rotate   D1/T113 的 G2D rotate。NV12 linear 两端,ROTATE/HFLIP/
 *                  VFLIP 任意组合单趟完成。
 *
 * 输入端零拷贝(DMABUF 吃解码 CAPTURE 的 dmabuf),输出端自带 MMAP 池并
 * EXPBUF 出去当显示 FB。一次任务同步完成(QBUF 两端 → 阻塞 DQBUF)。
 * 本模块独立可用:输入是任意布局匹配的 dmabuf,不限于解码输出。
 */

#ifndef _SRGNVDEC_ROT_V4L2_H_
#define _SRGNVDEC_ROT_V4L2_H_

#include <stdbool.h>
#include <stdint.h>

#ifndef SRGNVDEC_UAPI_PRESTABLE
#error "SRGNVDEC_UAPI_PRESTABLE 未定义 —— 链 srgnvdec::srgnvdec 或用 pkg-config srgnvdec 取编译标志"
#endif

#define ROT_MAX_CAP_BUFS	12	/* 显示保持 2 + 平滑储备上限 */

enum rot_backend {
	ROT_BACKEND_NONE = 0,
	ROT_BACKEND_CEDRUS,	/* cap.card == "cedrus-rotate" */
	ROT_BACKEND_SUN8I,	/* cap.card == "sun8i-rotate" */
};

struct rot_cap_buf {
	void *map;
	unsigned int length;
	int dmabuf_fd;
};

struct rot_ctx {
	int fd;
	enum rot_backend backend;
	bool streaming;

	/* 输入端(DMABUF):喂给驱动的输入格式,bpl/uv_off 已按 expect 校验 */
	unsigned int in_width, in_height;
	unsigned int in_bytesperline;
	unsigned int in_sizeimage;
	unsigned int in_count;

	/* 输出端(MMAP 池):S_CTRL 之后 G_FMT 读到的权威几何 */
	unsigned int cap_count;
	unsigned int cap_width, cap_height;
	unsigned int cap_bytesperline;
	unsigned int cap_sizeimage;
	unsigned int cap_uv_offset;	/* luma 平面大小 */
	struct rot_cap_buf cap[ROT_MAX_CAP_BUFS];
};

/* 遍历 /dev/video*,按设备表认后端。0 成功,path/backend 回填。 */
int rot_find_device(char *path, unsigned int path_len,
		    enum rot_backend *backend);

/*
 * 该后端能否单趟完成这组变换(参数须已归一化:最多一个镜像位)。
 * CEDRUS:镜像位非 0 时 rotate 必须是 0/180。SUN8I:恒真。
 */
bool rot_can_combine(enum rot_backend backend, unsigned int rotate,
		     bool hflip, bool vflip);

/*
 * 打开并配置到 STREAMON。in_w/in_h 是输入内容尺寸(行距由驱动按格式对齐
 * 规则推出)。expect_in_bpl / expect_in_uv_off 非 0 时,校验驱动为输入算出
 * 的 bytesperline / luma 平面大小与其一致——不一致说明输入 dmabuf 的布局
 * 和驱动的理解对不上,转出来必花屏,拦在这里。
 * rotate ∈ {0,90,180,270}(顺时针)。
 */
int rot_open(struct rot_ctx *r, const char *path, enum rot_backend backend,
	     unsigned int in_w, unsigned int in_h,
	     unsigned int expect_in_bpl, unsigned int expect_in_uv_off,
	     unsigned int in_count, unsigned int out_count,
	     unsigned int rotate, bool hflip, bool vflip);

/*
 * 转一帧:输入 dmabuf(挂 in_index 槽)→ cap[out_index]。同步。0 成功。
 */
int rot_process(struct rot_ctx *r, int in_dmabuf_fd, unsigned int in_index,
		unsigned int out_index);

void rot_close(struct rot_ctx *r);

#endif /* _SRGNVDEC_ROT_V4L2_H_ */
