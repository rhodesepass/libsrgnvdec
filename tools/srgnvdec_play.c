/*
 * srgnvdec_play — srgnvdec 的最小播放程序 / 验证工具，只依赖 srgnvdec + libdrm。
 *
 * 作用同 v4l2-request-test：把整条链路(mp4 解封装 → 解码 → dmabuf 导入
 * DRM plane)在没有 app 的情况下单独跑通，用来验证包本身。
 *
 * 解码路径走高层 srgnvdec_stream 接口(open/start/decode_sample/next_output +
 * 借帧模型)，NAL 切分、slice 解析、DPB 与 V4L2 controls 全在库内，本程序只管
 * 定速、循环与显示回流 —— 与 mediaplayer 同一条路径，验证的就是这层封装。
 * -H/-v 的宿主机仿真要打印每帧 frame_num/POC，仍用低层 parser/DPB 接口。
 *
 * 按 MP4 里的帧率定速播放，支持循环，Ctrl-C 干净退出(撤图层再走)。用法见
 * 下面的 usage_text。
 *
 * FB 的 modifier 必须跟 VDEC_CAP_PIXFMT 走同一个开关: F1C 的 cedrus 只吐
 * MB32 tiled 且显示侧只认 tiled；D1s 的 cedrus 两个都能吐，但它的 DE2 mixer
 * 压根没声明 ALLWINNER_TILED modifier(IN_FORMATS 里 NV12 只有 LINEAR)，所以
 * 也只有 linear 一条零拷贝路。选错就是 AddFB2 失败或花屏。
 */

#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>

#include <srgnvdec/mp4_demux.h>
#include <srgnvdec/playback.h>
#include <srgnvdec/nalu.h>
#include <srgnvdec/h264_parser.h>
#include <srgnvdec/h264_dpb.h>
#if SRGNVDEC_HAVE_H265
#include <srgnvdec/hevc_parser.h>
#include <srgnvdec/hevc_dpb.h>
#endif

static const char usage_text[] =
"用法: %s [选项] file.mp4\n"
"\n"
"  按 MP4 内的帧率解码上屏。Ctrl-C 干净退出。\n"
"\n"
"  -l, --loop[=N]   循环播放 N 遍；不带值 = 无限 (默认播 1 遍)\n"
"  -f, --fps N      覆盖 MP4 内的帧率定速\n"
"  --no-audio      禁用音频；-f 同样禁用音频\n"
"  --audio-card N  ALSA card，默认 0\n"
"  --audio-device N ALSA device，默认 0\n"
"  -n, --frames N   总共只解 N 帧就停 (跨轮累计)\n"
"  -p, --plane N    DRM plane 序号 (默认 0 = video 层)\n"
"  -H, --host       只跑宿主机仿真: 解析头 + DPB 重排验证，不碰硬件\n"
"  -v, --verbose    上屏前先跑一遍仿真，打印每帧 frame_num/poc/显示序\n"
"  -w N             N 帧原始 NV12 写到 /tmp/vdec_frame_%%u.raw\n"
"  -s N             dump 从第 N 帧开始 (配合 -w 取后段窗口)\n"
"      --rot N      顺时针旋转 0/90/180/270 后上屏 (走 PP 硬件)\n"
"      --hflip      水平镜像 (旋转之后作用)\n"
"      --vflip      垂直镜像 (旋转之后作用)\n"
"  -h, --help       本帮助\n"
"\n"
"  -w 一律在上屏点按显示序 dump 活动输出 buffer(无变换 = 解码 CAPTURE 池,\n"
"  带变换 = PP 输出池)，与 ffmpeg 参考同序同布局。\n"
"  环境变量 SRGNVDEC_ROT_FORCE_2PASS=1 强制拆两趟(编排等价性测试)。\n";

static const char *slice_type_str(uint8_t t)
{
	switch (t % 5) {
	case H264_SLICE_P: return "P";
	case H264_SLICE_B: return "B";
	case H264_SLICE_I: return "I";
	case H264_SLICE_SP: return "SP";
	case H264_SLICE_SI: return "SI";
	default: return "?";
	}
}

static const struct h264_sps *first_sps(struct h264_parser *p)
{
	int i;

	for (i = 0; i < 32; i++) {
		const struct h264_sps *s = h264_parser_get_sps(p, i);
		if (s)
			return s;
	}
	return NULL;
}

/* ---- host mode: header dump + display-order simulation ---- */

static int host_check(struct mp4_demux *m)
{
	struct h264_parser parser;
	struct h264_dpb dpb;
	const struct h264_sps *sps0;
	unsigned int max_ref = 4, max_frame_num = 16, i;
	int out, prev_poc = -1000000, gop_ok = 1, count = 0;
	/* 输出序地面真值：slot -> 喂入时的解码序号，OUT 行给外部脚本
	 * 对照 ffprobe 的 pts 表验证显示序(POC 自检是自我指涉，抓不到
	 * POC 本身算错) */
	int slot2idx[64];

	memset(slot2idx, -1, sizeof(slot2idx));

	h264_parser_init(&parser);
	if (h264_parser_parse_avcc(&parser, m->extradata, m->extradata_size) < 0)
		fprintf(stderr, "warning: failed to parse avcC\n");

	sps0 = first_sps(&parser);
	if (sps0) {
		max_ref = sps0->max_num_ref_frames ? sps0->max_num_ref_frames : 1;
		max_frame_num = 1 << (sps0->log2_max_frame_num_minus4 + 4);
	}
	/* 重排深度与 mediaplayer 完全一致(VUI 优先)，否则仿真结果对不上真机 */
	{
		unsigned int reorder = max_ref < 2 ? 2 : max_ref;

		if (sps0 && sps0->vui_reorder_valid)
			reorder = sps0->vui_max_num_reorder_frames;
		printf("sim reorder_depth=%u (vui_valid=%d)\n", reorder,
		       sps0 ? sps0->vui_reorder_valid : -1);
		h264_dpb_init(&dpb, max_ref * 2 + 5, max_ref, max_frame_num,
			      reorder);
	}

	printf("codec=H264 length_size=%u samples=%u %ux%u dur=%uus max_sample=%u\n",
	       m->nal_length_size, m->samples_count, m->width, m->height,
	       m->frame_duration_us, m->max_sample_size);

	for (i = 0; i < m->samples_count; i++) {
		const uint8_t *au = NULL;
		unsigned int cursor = 0, vcl_count = 0;
		struct nalu n;
		struct h264_slice_hdr hdr;
		struct h264_poc poc;
		struct vdec_h264_ctrls ctrl;
		bool have = false;
		uint64_t ts;
		int slot;

		if (mp4_read_sample(m, i, &au, NULL) != MP4_OK || !au)
			break;

		while (nalu_next_length_prefixed(au, m->samples[i].size,
						 m->nal_length_size, &cursor, &n)) {
			unsigned int t = nalu_h264_type(&n);

			if (t == H264_NAL_SPS || t == H264_NAL_PPS) {
				h264_parser_parse_param_nal(&parser, &n);
			} else if (t == H264_NAL_SLICE || t == H264_NAL_IDR) {
				vcl_count++;
				if (have)
					continue;
				if (h264_parser_parse_slice(&parser, &n, &hdr) < 0) {
					printf("  [%u] slice parse failed\n", i);
					break;
				}
				h264_parser_compute_poc(&parser, &hdr, &poc);
				have = true;
			}
		}
		if (!have)
			continue;
		if (vcl_count > 1)
			printf("  [%4u] WARNING: %u slices per frame "
			       "(mediaplayer will reject)\n", i, vcl_count);

		if (i < 32 || hdr.idr)
			printf("  [%4u] %-2s %s frame_num=%u poc=%d "
			       "hdr_bits(raw=%u epb=%u) size=%u%s\n",
			       i, slice_type_str(hdr.slice_type),
			       hdr.idr ? "IDR" : "   ", hdr.frame_num, poc.poc,
			       hdr.header_size, hdr.n_emulation_prevention_bytes,
			       m->samples[i].size,
			       m->samples[i].sync ? " sync" : "");

		if (hdr.idr) {
			while ((out = h264_dpb_next_output(&dpb, true)) >= 0) {
				if (dpb.pics[out].poc < prev_poc)
					gop_ok = 0;
				prev_poc = dpb.pics[out].poc;
				count++;
				printf("OUT %d\n", slot2idx[out]);
				h264_dpb_mark_displayed(&dpb, out);
			}
			prev_poc = -1000000; /* POC 每 IDR GOP 复位 */
		}
		if (h264_parser_fill_controls(&parser, &hdr, &poc, &ctrl) < 0)
			continue;
		slot = h264_dpb_begin_frame(&dpb, &hdr, &poc, &ts, &ctrl);
		if (slot < 0) {
			printf("  SIM: slot exhausted @%u\n", i);
			break;
		}
		slot2idx[slot] = (int)i;
		h264_dpb_end_frame(&dpb, &hdr);
		while ((out = h264_dpb_next_output(&dpb, false)) >= 0) {
			if (dpb.pics[out].poc < prev_poc)
				gop_ok = 0;
			prev_poc = dpb.pics[out].poc;
			count++;
			printf("OUT %d\n", slot2idx[out]);
			h264_dpb_mark_displayed(&dpb, out);
		}
	}
	while ((out = h264_dpb_next_output(&dpb, true)) >= 0) {
		if (dpb.pics[out].poc < prev_poc)
			gop_ok = 0;
		prev_poc = dpb.pics[out].poc;
		count++;
		printf("OUT %d\n", slot2idx[out]);
		h264_dpb_mark_displayed(&dpb, out);
	}
	printf("--- simulation: %d frames output, per-GOP POC monotonic: %s ---\n",
	       count, gop_ok ? "YES" : "NO");
	return gop_ok ? 0 : 1;
}


#if SRGNVDEC_HAVE_H265

/* ---- H.265: 参数集 dump + DPB 重排仿真 ---- */

static const char *hevc_slice_type_str(uint8_t t)
{
	return t == HEVC_SLICE_B ? "B" : t == HEVC_SLICE_P ? "P" : "I";
}

/* 取第一个有效 SPS —— hvcC 里通常只有一个 */
static const struct hevc_sps *hevc_first_sps(struct hevc_parser *p)
{
	int i;

	for (i = 0; i < HEVC_MAX_SPS_COUNT; i++) {
		const struct hevc_sps *s = hevc_parser_get_sps(p, i);
		if (s)
			return s;
	}
	return NULL;
}

/* DPB 池深：编码要求的 buffering + 在屏保持 + 余量 */
static unsigned int hevc_cap_count(const struct hevc_sps *sps)
{
	unsigned int n = (unsigned int)sps->max_dec_pic_buffering_minus1 + 1 + 4;

	if (n < 6)
		n = 6;
	if (n > HEVC_DPB_MAX_SLOTS)
		n = HEVC_DPB_MAX_SLOTS;
	return n;
}

static int host_check_h265(struct mp4_demux *m)
{
	struct hevc_parser p;
	struct hevc_dpb dpb;
	const struct hevc_sps *sps;
	int32_t slot_poc[HEVC_DPB_MAX_SLOTS];
	int slot2idx[HEVC_DPB_MAX_SLOTS];
	int out, prev_poc = -1000000, gop_ok = 1, count = 0;
	unsigned int i, w, h, multi_slice = 0;

	hevc_parser_init(&p);
	if (hevc_parser_parse_hvcc(&p, m->extradata, m->extradata_size) < 0) {
		fprintf(stderr, "hvcC parse failed\n");
		return 1;
	}
	sps = hevc_first_sps(&p);
	if (!sps) {
		fprintf(stderr, "no SPS in hvcC\n");
		return 1;
	}
	hevc_sps_crop(sps, &w, &h);
	printf("codec=H265 length_size=%u samples=%u coded=%ux%u visible=%ux%u dur=%uus\n",
	       m->nal_length_size, m->samples_count,
	       sps->pic_width_in_luma_samples, sps->pic_height_in_luma_samples,
	       w, h, m->frame_duration_us);
	printf("sim reorder_depth=%u max_dec_pic_buffering=%u num_st_rps=%u\n",
	       sps->max_num_reorder_pics, sps->max_dec_pic_buffering_minus1 + 1,
	       sps->num_short_term_ref_pic_sets);

	hevc_dpb_init(&dpb, (int)hevc_cap_count(sps),
		      sps->max_dec_pic_buffering_minus1 + 1,
		      sps->max_num_reorder_pics);
	memset(slot2idx, -1, sizeof(slot2idx));
	memset(slot_poc, 0, sizeof(slot_poc));

	for (i = 0; i < m->samples_count; i++) {
		const uint8_t *au = NULL;
		unsigned int cursor = 0, vcl_count = 0;
		struct nalu n;
		struct hevc_slice_hdr hdr;
		bool have = false;
		uint64_t ts;
		int slot;

		if (mp4_read_sample(m, i, &au, NULL) != MP4_OK || !au)
			break;

		while (nalu_next_length_prefixed(au, m->samples[i].size,
						 m->nal_length_size, &cursor, &n)) {
			unsigned int t = nalu_h265_type(&n);

			if (t == HEVC_NAL_VPS || t == HEVC_NAL_SPS ||
			    t == HEVC_NAL_PPS) {
				hevc_parser_parse_param_nal(&p, &n);
			} else if (hevc_nal_is_vcl(t)) {
				vcl_count++;
				if (have)
					continue;
				if (hevc_parser_parse_slice(&p, &n, &hdr) < 0 ||
				    hevc_parser_compute_poc(&p, &hdr) < 0) {
					printf("  [%u] slice parse failed\n", i);
					break;
				}
				have = true;
			}
		}
		if (!have)
			continue;
		if (vcl_count > 1) {
			multi_slice++;
			printf("  [%4u] WARNING: %u slices per frame "
			       "(单 slice/帧契约，解码会拒绝)\n", i, vcl_count);
		}

		if (i < 32 || hevc_nal_is_irap(hdr.nal_unit_type))
			printf("  [%4u] %-2s nal=%-2u poc=%-5d rps(S0=%u S1=%u) "
			       "hdr_bits=%u data_off=%u size=%u%s\n",
			       i, hevc_slice_type_str(hdr.slice_type),
			       hdr.nal_unit_type, hdr.poc,
			       hdr.rps.num_negative_pics, hdr.rps.num_positive_pics,
			       hdr.header_bit_size, hdr.data_byte_offset,
			       m->samples[i].size,
			       m->samples[i].sync ? " sync" : "");

		/* IRAP 前排空：POC 复位会和旧帧混排 */
		if (hevc_nal_is_irap(hdr.nal_unit_type)) {
			while ((out = hevc_dpb_next_output(&dpb, true)) >= 0) {
				if (slot_poc[out] < prev_poc)
					gop_ok = 0;
				prev_poc = slot_poc[out];
				count++;
				printf("OUT %d\n", slot2idx[out]);
				hevc_dpb_mark_displayed(&dpb, out);
			}
			prev_poc = -1000000;
		}

		slot = hevc_dpb_begin_frame(&dpb, &hdr, &ts);
		if (slot < 0) {
			printf("  SIM: slot exhausted @%u\n", i);
			break;
		}
		slot2idx[slot] = (int)i;
		slot_poc[slot] = hdr.poc;
		hevc_dpb_end_frame(&dpb, &hdr);

		while ((out = hevc_dpb_next_output(&dpb, false)) >= 0) {
			if (slot_poc[out] < prev_poc)
				gop_ok = 0;
			prev_poc = slot_poc[out];
			count++;
			printf("OUT %d\n", slot2idx[out]);
			hevc_dpb_mark_displayed(&dpb, out);
		}
	}
	while ((out = hevc_dpb_next_output(&dpb, true)) >= 0) {
		if (slot_poc[out] < prev_poc)
			gop_ok = 0;
		prev_poc = slot_poc[out];
		count++;
		printf("OUT %d\n", slot2idx[out]);
		hevc_dpb_mark_displayed(&dpb, out);
	}
	printf("--- simulation: %d frames output, multi_slice=%u, "
	       "per-GOP POC monotonic: %s ---\n",
	       count, multi_slice, gop_ok ? "YES" : "NO");
	return gop_ok ? 0 : 1;
}

#endif /* SRGNVDEC_HAVE_H265 */

#ifndef SRGNVDEC_PLAY_HOST_ONLY

#include <drm_fourcc.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include <srgnvdec/stream.h>

#ifndef DRM_FORMAT_MOD_ALLWINNER_TILED
#define DRM_FORMAT_MOD_VENDOR_ALLWINNER 0x09
#define DRM_FORMAT_MOD_ALLWINNER_TILED fourcc_mod_code(ALLWINNER, 1)
#endif

/* 与 VDEC_CAP_PIXFMT 同源，见文件头 */
#if SRGNVDEC_UAPI_PRESTABLE
#define SRGNVDEC_PLAY_FB_MODIFIER	DRM_FORMAT_MOD_ALLWINNER_TILED
#else
#define SRGNVDEC_PLAY_FB_MODIFIER	DRM_FORMAT_MOD_LINEAR
#endif

/* CLI 声明的显示变换,attach 进库后调用方只见借帧 API */
static struct vdec_transform g_tform;

struct display {
	int fd;
	uint32_t crtc_id;
	uint32_t plane_id;
	unsigned int screen_w, screen_h;
	uint32_t fb_ids[VDEC_PP_MAX_FRAMES];
};

static int display_open(struct display *d, struct srgnvdec_stream *stream,
			int plane_index)
{
	drmModeRes *res;
	drmModePlaneRes *planes;
	drmModeCrtc *crtc;
	unsigned int i;

	memset(d, 0, sizeof(*d));
	d->fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
	if (d->fd < 0) {
		fprintf(stderr, "open /dev/dri/card0: %s\n", strerror(errno));
		return -1;
	}
	drmSetClientCap(d->fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1);

	res = drmModeGetResources(d->fd);
	if (!res || !res->count_crtcs)
		return -1;
	d->crtc_id = res->crtcs[0];
	crtc = drmModeGetCrtc(d->fd, d->crtc_id);
	if (crtc) {
		d->screen_w = crtc->mode.hdisplay;
		d->screen_h = crtc->mode.vdisplay;
		drmModeFreeCrtc(crtc);
	}
	drmModeFreeResources(res);

	planes = drmModeGetPlaneResources(d->fd);
	if (!planes || (unsigned int)plane_index >= planes->count_planes) {
		fprintf(stderr, "bad plane index %d\n", plane_index);
		return -1;
	}
	d->plane_id = planes->planes[plane_index];
	drmModeFreePlaneResources(planes);

	/* FB 一律建在活动池上:PP 开 = 旋转输出池,关 = 解码 CAPTURE 池 */
	{
		struct vdec_out_geom g;

		srgnvdec_stream_output_geom(stream, &g);
		for (i = 0; i < srgnvdec_stream_output_count(stream); i++) {
			uint32_t handle = 0;
			uint32_t handles[4] = { 0 }, pitches[4] = { 0 },
				 offsets[4] = { 0 };
			uint64_t modifiers[4] = { 0 };

			if (drmPrimeFDToHandle(d->fd,
					       srgnvdec_stream_output_dmabuf(stream, i),
					       &handle) < 0) {
				fprintf(stderr, "PrimeFDToHandle[%u]: %s\n", i,
					strerror(errno));
				return -1;
			}
			handles[0] = handles[1] = handle;
			pitches[0] = pitches[1] = g.bytesperline;
			offsets[0] = 0;
			offsets[1] = g.uv_offset;
			modifiers[0] = modifiers[1] = SRGNVDEC_PLAY_FB_MODIFIER;

			if (drmModeAddFB2WithModifiers(d->fd, g.width, g.height,
						       DRM_FORMAT_NV12, handles,
						       pitches, offsets,
						       modifiers, &d->fb_ids[i],
						       DRM_MODE_FB_MODIFIERS) < 0) {
				fprintf(stderr, "AddFB2[%u]: %s\n", i,
					strerror(errno));
				return -1;
			}
		}
	}

	printf("display: plane %u crtc %u screen %ux%u\n", d->plane_id,
	       d->crtc_id, d->screen_w, d->screen_h);
	return 0;
}

static int display_show(struct display *d, const struct vdec_frame *f)
{
	unsigned int src_w = f->rect_w, src_h = f->rect_h;

	/* rect 之外是对齐 padding(可能被变换甩到任意一边),不上屏;不越屏 */
	if (d->screen_w && src_w > d->screen_w)
		src_w = d->screen_w;
	if (d->screen_h && src_h > d->screen_h)
		src_h = d->screen_h;

	return drmModeSetPlane(d->fd, d->plane_id, d->crtc_id,
			       d->fb_ids[f->slot], 0, 0, 0, src_w, src_h,
			       f->rect_x << 16, f->rect_y << 16, src_w << 16,
			       src_h << 16);
}

static void display_close(struct display *d, struct srgnvdec_stream *stream)
{
	unsigned int i;

	if (d->fd < 0)
		return;
	/* 先撤图层再删 FB：否则 RmFB 时 plane 还引用着它，屏上会留最后一帧 */
	drmModeSetPlane(d->fd, d->plane_id, d->crtc_id, 0, 0,
			0, 0, 0, 0, 0, 0, 0, 0);
	for (i = 0; i < srgnvdec_stream_output_count(stream); i++)
		if (d->fb_ids[i])
			drmModeRmFB(d->fd, d->fb_ids[i]);
	close(d->fd);
}

static long long now_us(void)
{
	struct timeval tv;
	gettimeofday(&tv, NULL);
	return (long long)tv.tv_sec * 1000000 + tv.tv_usec;
}

/* Ctrl-C / SIGTERM：置位后主循环收尾退出，好把 plane 关干净再走 */
static volatile sig_atomic_t stopping;

static void on_signal(int sig)
{
	(void)sig;
	stopping = 1;
}

static int playback_cancel(void *arg)
{
	(void)arg;
	return stopping;
}

static void dump_raw(const void *map, unsigned int size, unsigned int w,
		     unsigned int h, unsigned int bpl, unsigned int seq)
{
	char path[64];
	FILE *f;

	snprintf(path, sizeof(path), "/tmp/vdec_frame_%u.raw", seq);
	f = fopen(path, "wb");
	if (!f)
		return;
	fwrite(map, 1, size, f);
	fclose(f);
	printf("dumped %s (%u bytes, NV12 %ux%u bpl=%u)\n", path, size, w, h,
	       bpl);
}

/* 上屏点按显示序 dump 借到的帧(与 ffmpeg 参考同序同布局) */
static void dump_shown(const struct vdec_frame *f, unsigned int seq)
{
	dump_raw(f->map, f->sizeimage, f->width, f->height, f->bytesperline,
		 seq);
}

/* 播放会话把手:decode_sample 的 wait 回调也要摸到这一组状态 */
struct play_ctx {
	struct srgnvdec_stream *stream;
	struct srgnvdec_playback *playback;
	struct display disp;
	struct vdec_frame *held[2];	/* 在屏帧 + 押一拍的上一帧 */
	int64_t override_pts;
	bool fps_override;
	unsigned int frame_dur;
	unsigned int display_count;
	unsigned int dump_n, dump_start;
	bool fatal;
};

/*
 * 上屏一帧并倒手押帧记录。
 *
 * 在屏帧 + 上一帧都押住不许复用：SetPlane 返回不代表离屏，DEFE 对旧 buffer
 * 的引用还会撑一拍，立即复用会被 VE 覆写出黑闪/前后跳(和 app 的 prev_item
 * 同理)。押的是借来的帧,归还即解锁——codec/PP 差异都在库里。
 */
static void show_frame(struct play_ctx *p, struct vdec_frame *f)
{
	if (display_show(&p->disp, f) < 0)
		fprintf(stderr, "display failed\n");
	if (p->held[1])
		srgnvdec_stream_frame_release(p->stream, p->held[1]);
	p->held[1] = p->held[0];
	p->held[0] = f;
}

static void held_drop(struct play_ctx *p)
{
	if (p->held[1])
		srgnvdec_stream_frame_release(p->stream, p->held[1]);
	if (p->held[0])
		srgnvdec_stream_frame_release(p->stream, p->held[0]);
	p->held[0] = p->held[1] = NULL;
}

/* 定速 + 借帧 + 上屏 + 押帧 + dump 窗口,所有出帧都走这一个口 */
static int show_slot(struct play_ctx *p, int out)
{
	struct vdec_frame *f;
	int wait_rc;

	f = srgnvdec_stream_frame_acquire(p->stream, out);
	if (!f) {
		fprintf(stderr, "acquire slot %d: %s\n", out, strerror(errno));
		p->fatal = true;
		return -1;
	}
	wait_rc = srgnvdec_playback_wait(p->playback,
		p->fps_override ? p->override_pts : f->pts_us,
		p->fps_override ? p->frame_dur : f->duration_us,
		playback_cancel, NULL);
	p->override_pts += p->frame_dur;
	if (wait_rc != 0) {
		srgnvdec_stream_frame_release(p->stream, f);
		if (wait_rc < 0 && !stopping)
			p->fatal = true;
		return wait_rc < 0 ? -1 : 0;
	}
	p->display_count++;
	if (p->dump_n && p->display_count > p->dump_start &&
	    p->display_count <= p->dump_start + p->dump_n)
		dump_shown(f, p->display_count - 1);
	show_frame(p, f);
	return 0;
}

static int drain_outputs(struct play_ctx *p, bool flush)
{
	int out;

	while ((out = srgnvdec_stream_next_output(p->stream, flush)) >= 0)
		if (show_slot(p, out) < 0)
			return -1;
	return 0;
}

/*
 * decode_sample 报"无空闲 CAPTURE 槽"时的回收路径:先按重排规则出帧,
 * 出不来就强排一帧 —— 上屏会把 held 押着的旧槽还回去。连强排都没帧可出
 * 说明槽真被押光了,返回负值让本次 decode 以 AGAIN 收场。
 */
static int wait_capture(void *arg)
{
	struct play_ctx *p = arg;
	int out = srgnvdec_stream_next_output(p->stream, false);

	if (out < 0)
		out = srgnvdec_stream_next_output(p->stream, true);
	if (out < 0)
		return -1;
	return show_slot(p, out);
}

/* loop_count: 播几遍，0 = 无限(靠信号或 limit 停)。codec 分派在库内。 */
static int device_decode(const char *input, int fps_override, int plane_index,
			 unsigned int dump_n, unsigned int dump_start,
			 unsigned int limit, unsigned int loop_count,
			 const struct srgnvdec_playback_config *audio_config)
{
	struct srgnvdec_stream *stream = NULL;
	const struct srgnvdec_stream_info *info = NULL;
	struct srgnvdec_stream_config config = { 0 };
	struct play_ctx p;
	unsigned int i = 0, pass, passes_done = 0, decode_count = 0;
	long long decode_us_total = 0;
	bool display_opened = false;
	int rc = -1;

	if (srgnvdec_stream_open(&stream, input, &info) < 0)
		return -1;

	{
		/* 库给推荐值,整机 CMA 预算在调用方钳:大图 9 格,小图 16 格 */
		unsigned int cap_max = info->coded_width * info->coded_height >=
				       600 * 1000 ? 9 : 16;

		config.capture_buffers = info->capture_buffers;
		if (config.capture_buffers > cap_max)
			config.capture_buffers = cap_max;
		if (config.capture_buffers < info->capture_floor)
			config.capture_buffers = info->capture_floor;
	}
	config.output_buffers = 2;
	config.output_buffer_size = info->max_au_size;

	memset(&p, 0, sizeof(p));
	p.stream = stream;
	p.dump_n = dump_n;
	p.dump_start = dump_start;
	p.fps_override = fps_override > 0;
	p.frame_dur = fps_override > 0 ? 1000000u / (unsigned int)fps_override :
		      info->frame_duration_us;
	if (srgnvdec_playback_open(&p.playback, input, audio_config) < 0)
		goto out;

	printf("%s: coded %ux%u visible %ux%u max_ref=%u reorder=%u "
	       "cap_bufs=%u frame_dur=%uus samples=%u\n",
	       info->codec == SRGNVDEC_STREAM_CODEC_H265 ? "h265" : "h264",
	       info->coded_width, info->coded_height, info->display_width,
	       info->display_height, info->max_ref_frames, info->reorder_depth,
	       config.capture_buffers, p.frame_dur, info->sample_count);

	/* 路径留空 = 自动探测 cedrus */
	if (srgnvdec_stream_start(stream, &config) < 0)
		goto out;

	/* out_count 3 = held 2 + 在手 1;identity 时零成本直通 */
	if (srgnvdec_stream_attach_pp(stream, &g_tform, 3) < 0)
		goto out;
	{
		struct vdec_out_geom g;

		srgnvdec_stream_output_geom(stream, &g);
		printf("out: %ux%u bpl=%u uv_off=%u rect=%u,%u %ux%u pp=%d\n",
		       g.width, g.height, g.bytesperline, g.uv_offset, g.rect_x,
		       g.rect_y, g.rect_w, g.rect_h,
		       (int)srgnvdec_stream_pp_enabled(stream));
	}

	if (display_open(&p.disp, stream, plane_index) < 0)
		goto out;
	display_opened = true;

	/*
	 * 循环播放不 reset：素材以 IDR/IRAP 开头，上一轮排空后只剩 held[] 那
	 * 两格还被借帧锁押着，下一轮取空闲槽时自然避开它们 —— 正是我们要的
	 * "回绕那一刻屏上的帧别被覆写"。POC 由 IDR/IRAP 自己复位。
	 */
	for (pass = 0; !stopping && (!loop_count || pass < loop_count); pass++) {
	for (i = 0; i < info->sample_count && !stopping &&
	     (!limit || decode_count < limit); i++) {
		long long t0;
		int drc;

		/*
		 * mid-stream 关键帧 = 新 GOP，喂之前先排空上一 GOP：新 GOP 的
		 * POC 复位为 0，一旦喂进去，min-POC bump 会先吐它、旧帧反排
		 * 其后 —— 屏上表现为每个 GOP 边界一次帧序回跳。
		 */
		if (i > 0 && srgnvdec_stream_sample_is_sync(stream, i) &&
		    drain_outputs(&p, true) < 0)
			goto out;

		t0 = now_us();
		drc = srgnvdec_stream_decode_sample(stream, i, wait_capture,
						    &p);
		if (p.fatal)
			goto out;
		if (drc == SRGNVDEC_STREAM_SKIP)
			continue;
		if (drc == SRGNVDEC_STREAM_AGAIN) {
			/* wait 回调连强排都腾不出槽,丢这帧(与旧行为一致) */
			fprintf(stderr, "no free slot @%u\n", i);
			continue;
		}
		if (drc == SRGNVDEC_STREAM_SOURCE_LOST) {
			fprintf(stderr, "source lost @%u\n", i);
			goto out;
		}
		if (drc != SRGNVDEC_STREAM_OK) {
			fprintf(stderr, "decode failed @%u\n", i);
			goto out;
		}
		decode_us_total += now_us() - t0;
		decode_count++;

		if (drain_outputs(&p, false) < 0)
			goto out;
	}

	/* 本轮结束：按档期排空重排队列，再回绕 */
	if (drain_outputs(&p, true) < 0)
		goto out;

	/* 只有真跑到素材末尾才算播完一遍；被 -n/信号截断的那轮不计 */
	if (i >= info->sample_count)
		passes_done++;
	if (stopping || (limit && decode_count >= limit))
		break;
	} /* pass */

	if (!stopping && !p.fatal && i >= info->sample_count &&
	    srgnvdec_playback_finish(p.playback, playback_cancel, NULL) < 0)
		goto out;

	printf("decoded %u, displayed %u frames in %u pass(es), avg decode %lld us/frame\n",
	       decode_count, p.display_count, passes_done,
	       decode_count ? decode_us_total / decode_count : 0);
	rc = decode_count > 0 ? 0 : -1;

out:
	srgnvdec_playback_close(p.playback);
	held_drop(&p);
	if (display_opened)
		display_close(&p.disp, stream);
	srgnvdec_stream_close(stream);
	return rc;
}

#endif /* !SRGNVDEC_PLAY_HOST_ONLY */

int main(int argc, char *argv[])
{
	static const struct option longopts[] = {
		{ "host",    no_argument,       NULL, 'H' },
		{ "verbose", no_argument,       NULL, 'v' },
		{ "loop",    optional_argument, NULL, 'l' },
		{ "fps",     required_argument, NULL, 'f' },
		{ "plane",   required_argument, NULL, 'p' },
		{ "frames",  required_argument, NULL, 'n' },
		{ "rot",     required_argument, NULL, 1001 },
		{ "hflip",   no_argument,       NULL, 1002 },
		{ "vflip",   no_argument,       NULL, 1003 },
		{ "no-audio", no_argument,      NULL, 1004 },
		{ "audio-card", required_argument, NULL, 1005 },
		{ "audio-device", required_argument, NULL, 1006 },
		{ "help",    no_argument,       NULL, 'h' },
		{ NULL, 0, NULL, 0 },
	};
	const char *input = NULL;
	bool host_only = false, verbose = false;
	int fps = 0, plane_index = 0;
	unsigned int dump_n = 0, dump_start = 0, limit = 0;
	unsigned int loop_count = 1;	/* 默认播一遍 */
	unsigned int rot = 0;
	bool hflip = false, vflip = false;
	int opt, rc;
	struct srgnvdec_playback_config audio_config = {
		.audio = SRGNVDEC_HAVE_AAC,
	};

	if (!srgnvdec_abi_ok()) {
		fprintf(stderr,
			"ABI 不一致: 库按 uapi_prestable=%u 编，本程序按 %u 看头文件\n",
			srgnvdec_lib_uapi_prestable, (unsigned int)SRGNVDEC_UAPI_PRESTABLE);
		return 1;
	}
	while ((opt = getopt_long(argc, argv, "Hvl::f:p:w:s:n:h", longopts,
				  NULL)) != -1) {
		switch (opt) {
		case 'H': host_only = true; break;
		case 'v': verbose = true; break;
		/* -l 不带值 = 无限循环；--loop=N / -lN = N 遍 */
		case 'l': loop_count = optarg ? (unsigned int)atoi(optarg) : 0;
			  break;
		case 'f': {
			char *end;
			long value;

			errno = 0;
			value = strtol(optarg, &end, 10);
			if (errno || !*optarg || *end || value < 1 || value > 1000000) {
				fprintf(stderr, "--fps 必须是 1..1000000 的整数\n");
				return 1;
			}
			fps = (int)value;
			break;
		}
		case 'p': plane_index = atoi(optarg); break;
		case 'w': dump_n = (unsigned int)atoi(optarg); break;
		case 's': dump_start = (unsigned int)atoi(optarg); break;
		case 'n': limit = (unsigned int)atoi(optarg); break;
		case 1001:
			rot = (unsigned int)atoi(optarg);
			if (rot != 0 && rot != 90 && rot != 180 && rot != 270) {
				fprintf(stderr, "--rot 只认 0/90/180/270\n");
				return 1;
			}
			break;
		case 1002: hflip = true; break;
		case 1003: vflip = true; break;
		case 1004: audio_config.audio = false; break;
		case 1005:
		case 1006: {
			char *end;
			unsigned long value;

			errno = 0;
			value = strtoul(optarg, &end, 10);
			if (errno || !*optarg || *end || optarg[0] == '-' ||
			    value > 0xffffffffUL)
				return 1;
			if (opt == 1005)
				audio_config.card = (unsigned int)value;
			else
				audio_config.device = (unsigned int)value;
			break;
		}
		case 'h':
		default:
			fprintf(stderr, usage_text, argv[0]);
			return opt == 'h' ? 0 : 1;
		}
	}
	if (optind >= argc) {
		fprintf(stderr, "missing input file\n");
		return 1;
	}
	input = argv[optind];
	if (fps > 0)
		audio_config.audio = false;

	/*
	 * 重排仿真要把整条码流的头解一遍、打印每帧 frame_num/POC，走低层
	 * parser/DPB 接口，只在 -H/-v 时跑；正常播放由 stream 会话自己解头。
	 */
	rc = 0;
	if (host_only || verbose) {
		struct mp4_demux m;

		if (mp4_open(&m, input) < 0)
			return 1;
		if (m.codec == MP4_CODEC_H264) {
			rc = host_check(&m);
#if SRGNVDEC_HAVE_H265
		} else if (m.codec == MP4_CODEC_H265) {
			rc = host_check_h265(&m);
#endif
		} else {
			fprintf(stderr, m.codec == MP4_CODEC_H265 ?
				"这是 HEVC 素材，但本次构建没编入 H.265"
				"(用 -DSRGNVDEC_WITH_H265=ON)\n" :
				"unsupported codec in mp4\n");
			rc = 1;
		}
		mp4_close(&m);
	}

#ifndef SRGNVDEC_PLAY_HOST_ONLY
	g_tform.rot = rot;
	g_tform.hflip = hflip;
	g_tform.vflip = vflip;
	if (!host_only && rc == 0) {
		signal(SIGINT, on_signal);
		signal(SIGTERM, on_signal);
		rc = device_decode(input, fps, plane_index, dump_n, dump_start,
				   limit, loop_count, &audio_config);
	}
#else
	(void)host_only; (void)fps; (void)plane_index; (void)dump_n;
	(void)dump_start; (void)limit; (void)loop_count;
	(void)audio_config;
	if (rot || hflip || vflip)
		fprintf(stderr, "host-only 构建忽略 --rot/--hflip/--vflip\n");
#endif

	return rc ? 1 : 0;
}
