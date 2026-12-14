#include "stream.h"
#include "startup_prefetch.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "h264_dpb.h"
#include "h264_parser.h"
#include "mp4_demux.h"
#include "nalu.h"
#include "vdec_codec.h"
#include "vdec_v4l2.h"
#if SRGNVDEC_HAVE_H265
#include "hevc_ctrls.h"
#include "hevc_dpb.h"
#include "hevc_parser.h"
#endif

#define SRGNVDEC_FALLBACK_REORDER_DEPTH 2

struct srgnvdec_stream {
	struct mp4_demux demux;
	struct srgnvdec_stream_info info;
	struct h264_parser h264_parser;
	struct h264_dpb h264_dpb;
#if SRGNVDEC_HAVE_H265
	struct hevc_parser hevc_parser;
	struct hevc_dpb hevc_dpb;
#endif
	struct vdec_ctx vdec;
	bool decoder_open;
	bool live;
	unsigned int h264_log2_frame_num_minus4;
	bool first_sample_cached;
	bool need_random_access;
	struct startup_prefetch prefetch;
	unsigned int startup_prefix;
	unsigned int startup_decoded;
	/* 交给显示路径、尚未回流的解码槽位。reset 时这些槽位必须继续占位。
	 * PP 开启时 lock/unlock 在 frame_acquire 里背靠背调用(旋转是同步的,
	 * 解码槽位当场归还),掩码自然恒为 0,不必为两条路径分叉。 */
	uint32_t on_screen_mask;
	unsigned int decoding_sample;
	int64_t slot_pts[VDEC_PP_MAX_FRAMES];
	int64_t slot_duration[VDEC_PP_MAX_FRAMES];
};

static int h264_display_size(const struct h264_sps *sps,
			     unsigned int coded_width,
			     unsigned int coded_height,
			     unsigned int *display_width,
			     unsigned int *display_height)
{
	unsigned int crop_unit_x = 1;
	unsigned int crop_unit_y = 1;
	uint64_t crop_x;
	uint64_t crop_y;

	*display_width = coded_width;
	*display_height = coded_height;
	if (!sps->frame_cropping_flag)
		return 0;

	if (!sps->separate_colour_plane_flag) {
		if (sps->chroma_format_idc == 1 || sps->chroma_format_idc == 2)
			crop_unit_x = 2;
		if (sps->chroma_format_idc == 1)
			crop_unit_y = 2;
	}
	crop_x = ((uint64_t)sps->frame_crop_left_offset + sps->frame_crop_right_offset) *
		 crop_unit_x;
	crop_y = ((uint64_t)sps->frame_crop_top_offset + sps->frame_crop_bottom_offset) *
		 crop_unit_y;
	if (crop_x >= coded_width || crop_y >= coded_height)
		return -1;

	*display_width -= crop_x;
	*display_height -= crop_y;
	return 0;
}

static bool cedrus_dimensions(unsigned int w, unsigned int h)
{
	return w >= 16 && w <= 4096 && h >= 16 && h <= 2304;
}

static uint64_t align_up(uint64_t size, unsigned int alignment)
{
	return (size + alignment - 1) / alignment * alignment;
}

int srgnvdec_d1s_estimate_dma_bytes(const struct srgnvdec_stream_info *info,
			      unsigned int capture_buffers, unsigned int output_buffers,
			      unsigned int output_buffer_size, unsigned int pp_buffers,
			      uint64_t *bytes)
{
	uint64_t w, h, picture, fixed;

	if (!info || !bytes || !cedrus_dimensions(info->coded_width, info->coded_height) ||
	    !info->mv_bytes_per_capture || !capture_buffers || capture_buffers > VDEC_MAX_CAP_BUFS ||
	    !output_buffers || output_buffers > VDEC_MAX_OUT_BUFS || !output_buffer_size ||
	    pp_buffers > VDEC_PP_MAX_FRAMES)
		return -1;
	w = info->coded_width;
	h = info->coded_height;
	picture = align_up(align_up(w, 32) * align_up(h, 32) * 3 / 2, 4096);
	if (info->codec == SRGNVDEC_STREAM_CODEC_H264) {
		/* cedrus_h264_start(): 18 个硬件槽位及邻居信息。 */
		uint64_t pic_info = 18 * (w > 2048 ? 16384 : 4096) + h * 128;
		fixed = align_up(pic_info > 130 * 1024 ? pic_info : 130 * 1024, 4096) +
			32 * 1024;
		if (w > 2048)
			fixed += align_up(align_up(w, 32) * 12, 4096) +
				 align_up(align_up(w, 64) * 10, 4096);
	} else if (info->codec == SRGNVDEC_STREAM_CODEC_H265) {
		fixed = align_up(794 * 1024, 4096) + 4096;
	} else {
		return -1;
	}
	*bytes = fixed + (capture_buffers + pp_buffers) * picture +
		capture_buffers * align_up(info->mv_bytes_per_capture, 4096) +
		output_buffers * align_up(output_buffer_size, 4096);
	return 0;
}

static int h264_info(const struct h264_sps *sps, struct srgnvdec_stream_info *info)
{
	if (!sps)
		return SRGNVDEC_STREAM_ERROR;
	if (!sps->frame_mbs_only_flag || sps->chroma_format_idc != 1 ||
	    sps->bit_depth_luma_minus8 || sps->bit_depth_chroma_minus8 ||
	    sps->qpprime_y_zero_transform_bypass_flag ||
	    (sps->profile_idc != 66 && sps->profile_idc != 77 && sps->profile_idc != 100)) {
		fprintf(stderr, "srgnvdec: H.264 requires progressive 8-bit 4:2:0 Baseline/Main/High\n");
		return SRGNVDEC_STREAM_UNSUPPORTED;
	}

	info->codec = SRGNVDEC_STREAM_CODEC_H264;
	info->coded_width = (sps->pic_width_in_mbs_minus1 + 1) * 16;
	info->coded_height = (sps->pic_height_in_map_units_minus1 + 1) * 16;
	if (!cedrus_dimensions(info->coded_width, info->coded_height))
		return SRGNVDEC_STREAM_UNSUPPORTED;
	if (h264_display_size(sps, info->coded_width, info->coded_height,
			      &info->display_width, &info->display_height) < 0) {
		fprintf(stderr, "srgnvdec: invalid H.264 crop\n");
		return -1;
	}
	if (sps->frame_crop_left_offset || sps->frame_crop_top_offset)
		return SRGNVDEC_STREAM_UNSUPPORTED; /* 当前显示路径从左上角取图 */

	info->mv_bytes_per_capture = (info->coded_width / 16) * (info->coded_height / 16) *
		(sps->direct_8x8_inference_flag ? 32 : 64);
	info->max_ref_frames = sps->max_num_ref_frames ?
				 sps->max_num_ref_frames : 1;
	if (sps->vui_reorder_valid) {
		info->reorder_depth = sps->vui_max_num_reorder_frames;
		info->capture_buffers = sps->vui_max_dec_frame_buffering + 4;
		info->capture_floor = sps->vui_max_dec_frame_buffering + 3;
	} else {
		info->reorder_depth = info->max_ref_frames <
			SRGNVDEC_FALLBACK_REORDER_DEPTH ?
			SRGNVDEC_FALLBACK_REORDER_DEPTH : info->max_ref_frames;
		/* 逐行 H.264 的 DPB 至多 16 幅，参考与重排共用这份空间。 */
		unsigned int dpb = info->max_ref_frames + info->reorder_depth;
		info->capture_buffers = (dpb > 16 ? 16 : dpb) + 3;
		info->capture_floor = info->capture_buffers;
	}
	if (info->capture_floor < 5)
		info->capture_floor = 5;
	return 0;
}

static int stream_open_h264(struct srgnvdec_stream *s)
{
	h264_parser_init(&s->h264_parser);
	s->info.codec = SRGNVDEC_STREAM_CODEC_H264;
	return h264_parser_parse_avcc(&s->h264_parser, s->demux.extradata,
				      s->demux.extradata_size);
}

static int check_active_info(const struct srgnvdec_stream_info *session,
			     const struct srgnvdec_stream_info *active)
{
	if (session->coded_width != active->coded_width || session->coded_height != active->coded_height ||
	    session->display_width != active->display_width || session->display_height != active->display_height ||
	    session->mv_bytes_per_capture != active->mv_bytes_per_capture ||
	    session->max_ref_frames != active->max_ref_frames || session->reorder_depth != active->reorder_depth ||
	    session->capture_buffers != active->capture_buffers) {
		fprintf(stderr, "srgnvdec: SPS changed decoder geometry or DPB requirements\n");
		return SRGNVDEC_STREAM_UNSUPPORTED;
	}
	return 0;
}

#if SRGNVDEC_HAVE_H265
static int check_tile_axis(unsigned int ctbs, unsigned int count, bool uniform,
			   const uint8_t *sizes_minus1)
{
	if (count > ctbs)
		return SRGNVDEC_STREAM_ERROR;
	if (uniform)
		return (ctbs + count - 1) / count <= 256 ? 0 : SRGNVDEC_STREAM_UNSUPPORTED;
	for (unsigned int i = 0; i + 1 < count; i++) {
		unsigned int used = (unsigned int)sizes_minus1[i] + 1;
		if (used >= ctbs)
			return SRGNVDEC_STREAM_ERROR;
		ctbs -= used;
	}
	return ctbs <= 256 ? 0 : SRGNVDEC_STREAM_UNSUPPORTED;
}

static int check_hevc_picture(const struct hevc_sps *sps, const struct hevc_pps *pps,
			      const struct hevc_slice_hdr *slice)
{
	unsigned int cols = pps->num_tile_columns_minus1 + 1;
	unsigned int rows = pps->num_tile_rows_minus1 + 1;
	if (pps->pps_scaling_list_data_present_flag ||
	    (pps->tiles_enabled_flag && pps->entropy_coding_sync_enabled_flag))
		return SRGNVDEC_STREAM_UNSUPPORTED;
	if (slice->nuh_temporal_id_plus1 > sps->max_sub_layers_minus1 + 1)
		return SRGNVDEC_STREAM_ERROR;
	if (!(pps->tiles_enabled_flag || pps->entropy_coding_sync_enabled_flag))
		return 0;

	/* Cedrus 的 tile 宽高控制只有 8 位。WPP 也走同一条按 CTB 定位的路径。 */
	bool uniform = !pps->tiles_enabled_flag || pps->uniform_spacing_flag;
	int rc = check_tile_axis(sps->pic_width_in_ctbs_y, cols, uniform, pps->column_width_minus1);
	if (rc < 0)
		return rc;
	rc = check_tile_axis(sps->pic_height_in_ctbs_y, rows, uniform, pps->row_height_minus1);
	if (rc < 0)
		return rc;
	unsigned int substreams = pps->tiles_enabled_flag ? cols * rows : sps->pic_height_in_ctbs_y;
	return slice->num_entry_point_offsets < substreams ? 0 : SRGNVDEC_STREAM_ERROR;
}

static int hevc_info(const struct hevc_sps *sps, struct srgnvdec_stream_info *info)
{
	if (!sps) {
		fprintf(stderr, "srgnvdec: missing HEVC SPS\n");
		return -1;
	}
	if (sps->scaling_list_enabled_flag) {
		fprintf(stderr, "srgnvdec: HEVC scaling lists are unsupported\n");
		return SRGNVDEC_STREAM_UNSUPPORTED;
	}
	if (sps->bit_depth_luma_minus8 || sps->bit_depth_chroma_minus8 ||
	    sps->chroma_format_idc != 1) {
		fprintf(stderr, "srgnvdec: only 8-bit 4:2:0 HEVC is supported\n");
		return SRGNVDEC_STREAM_UNSUPPORTED;
	}

	info->codec = SRGNVDEC_STREAM_CODEC_H265;
	info->coded_width = sps->pic_width_in_luma_samples;
	info->coded_height = sps->pic_height_in_luma_samples;
	if (!cedrus_dimensions(info->coded_width, info->coded_height))
		return SRGNVDEC_STREAM_UNSUPPORTED;
	if (((uint64_t)sps->conf_win_left_offset + sps->conf_win_right_offset) * 2 >= info->coded_width ||
	    ((uint64_t)sps->conf_win_top_offset + sps->conf_win_bottom_offset) * 2 >= info->coded_height)
		return SRGNVDEC_STREAM_ERROR;
	if (sps->conf_win_left_offset || sps->conf_win_top_offset)
		return SRGNVDEC_STREAM_UNSUPPORTED;
	hevc_sps_crop(sps, &info->display_width, &info->display_height);
	info->mv_bytes_per_capture = sps->pic_size_in_ctbs_y * 160 + 1024;
	info->max_ref_frames = sps->max_dec_pic_buffering_minus1 + 1;
	info->reorder_depth = sps->max_num_reorder_pics;
	info->capture_buffers = info->max_ref_frames + 4;
	info->capture_floor = info->max_ref_frames + 2;
	if (info->capture_floor < 5)
		info->capture_floor = 5;
	return 0;
}

static int stream_open_h265(struct srgnvdec_stream *s, const uint8_t *hvcc,
			    unsigned int size)
{
	hevc_parser_init(&s->hevc_parser);
	s->info.codec = SRGNVDEC_STREAM_CODEC_H265;
	int rc = hevc_parser_parse_hvcc(&s->hevc_parser, hvcc, size);
	if (rc < 0 || !s->live)
		return rc;
	for (unsigned int i = 0; i < HEVC_MAX_SPS_COUNT; i++) {
		const struct hevc_sps *sps = hevc_parser_get_sps(&s->hevc_parser, i);
		if (sps) {
			if (!hevc_parser_has_vps(&s->hevc_parser, sps))
				return SRGNVDEC_STREAM_ERROR;
			return hevc_info(sps, &s->info);
		}
	}
	return SRGNVDEC_STREAM_ERROR;
}

int srgnvdec_stream_open_hevc_live(struct srgnvdec_stream **out,
				   const uint8_t *hvcc, unsigned int size)
{
	if (!out || !hvcc || size < 23)
		return -1;
	*out = calloc(1, sizeof(**out));
	if (!*out)
		return -1;
	struct srgnvdec_stream *s = *out;
	s->demux.fd = -1;
	s->demux.nal_length_size = (hvcc[21] & 3) + 1;
	s->live = true;
	int rc = stream_open_h265(s, hvcc, size);
	if (rc < 0) {
		free(s);
		*out = NULL;
		return rc;
	}
	return 0;
}
#endif

static int handle_au(struct srgnvdec_stream *s, const uint8_t *au,
		     unsigned int size, srgnvdec_stream_wait_fn wait_fn, void *wait_arg);

int srgnvdec_stream_open(struct srgnvdec_stream **stream, const char *path,
			 const struct srgnvdec_stream_info **info)
{
	struct srgnvdec_stream *s;
	int rc = -1;

	if (!stream || !path)
		return -1;
	*stream = NULL;
	if (info)
		*info = NULL;

	s = calloc(1, sizeof(*s));
	if (!s)
		return -1;
	rc = mp4_open(&s->demux, path);
	if (rc < 0) {
		rc = rc == MP4_ERR_LIMIT ? SRGNVDEC_STREAM_LIMIT : SRGNVDEC_STREAM_ERROR;
		goto error;
	}
	rc = SRGNVDEC_STREAM_UNSUPPORTED;

	if (s->demux.codec == MP4_CODEC_H264)
		rc = stream_open_h264(s);
#if SRGNVDEC_HAVE_H265
	else if (s->demux.codec == MP4_CODEC_H265)
		rc = stream_open_h265(s, s->demux.extradata, s->demux.extradata_size);
#endif
	else
		fprintf(stderr, "srgnvdec: unsupported codec%s\n",
			s->demux.codec == MP4_CODEC_H265 ?
			" (HEVC not built in)" : "");
	if (rc < 0)
		goto error;

	const uint8_t *au;
	uint32_t size;
	rc = mp4_read_sample(&s->demux, 0, &au, &size);
	if (rc != MP4_OK) {
		rc = rc == MP4_ERR_IO ? SRGNVDEC_STREAM_SOURCE_LOST : SRGNVDEC_STREAM_ERROR;
		goto error;
	}
	s->need_random_access = true;
	rc = handle_au(s, au, size, NULL, NULL);
	if (rc < 0)
		goto error;
	s->first_sample_cached = true;
	s->info.sample_count = s->demux.samples_count;
	s->info.max_au_size = s->demux.max_sample_size;
	s->info.frame_duration_us = s->demux.frame_duration_us ?
				    s->demux.frame_duration_us : 33333;
	s->info.duration_us = s->demux.duration_us;
	if (s->info.reorder_depth)
		s->startup_prefix = mp4_startup_ordered_prefix(&s->demux);
	*stream = s;
	if (info)
		*info = &s->info;
	return 0;

error:
	mp4_close(&s->demux);
	free(s);
	return rc;
}

int srgnvdec_stream_start(struct srgnvdec_stream *s,
			  const struct srgnvdec_stream_config *config)
{
	const struct vdec_codec *codec;
	char video_path[32];
	char media_path[32];
	const char *video;
	const char *media;

	if (!s || !config || s->decoder_open || !config->capture_buffers ||
	    !config->output_buffers || !config->output_buffer_size)
		return -1;
	if (config->capture_buffers < s->info.capture_floor)
		return SRGNVDEC_STREAM_LIMIT;
	if (s->info.max_au_size > config->output_buffer_size) {
		fprintf(stderr, "srgnvdec: max AU %u exceeds output buffer %u\n",
			s->info.max_au_size, config->output_buffer_size);
		return SRGNVDEC_STREAM_LIMIT;
	}

	video = config->video_path;
	media = config->media_path;
	if (!!video != !!media)
		return -1;
	if (!video || !media) {
		if (vdec_find_device(video_path, sizeof(video_path),
				     media_path, sizeof(media_path)) < 0)
			return -1;
		video = video_path;
		media = media_path;
	}

	codec = s->info.codec == SRGNVDEC_STREAM_CODEC_H264 ?
		&vdec_codec_h264 :
#if SRGNVDEC_HAVE_H265
		&vdec_codec_h265;
#else
		NULL;
#endif
	if (!codec || vdec_open(&s->vdec, codec, video, media,
				s->info.coded_width, s->info.coded_height,
				config->capture_buffers, config->output_buffers,
				config->output_buffer_size) < 0)
		return -1;
	s->vdec.slow_threshold_us = config->slow_threshold_us;
	s->decoder_open = true;
	s->prefetch.armed = config->prefetch_nand_startup && !s->live;

	if (s->info.codec == SRGNVDEC_STREAM_CODEC_H264) {
		unsigned int max_frame_num = 1U << (s->h264_log2_frame_num_minus4 + 4);
		h264_dpb_init(&s->h264_dpb, config->capture_buffers,
			      s->info.max_ref_frames, max_frame_num,
			      s->info.reorder_depth);
	}
#if SRGNVDEC_HAVE_H265
	else {
		hevc_dpb_init(&s->hevc_dpb, config->capture_buffers,
			      s->info.max_ref_frames, s->info.reorder_depth);
	}
#endif
	return 0;
}

void srgnvdec_stream_close(struct srgnvdec_stream *s)
{
	if (!s)
		return;
	startup_prefetch_stop(&s->prefetch);
	if (s->decoder_open)
		vdec_close(&s->vdec);
	mp4_close(&s->demux);
	free(s);
}

const struct srgnvdec_stream_info *
srgnvdec_stream_get_info(const struct srgnvdec_stream *s)
{
	return s ? &s->info : NULL;
}

bool srgnvdec_stream_sample_is_sync(const struct srgnvdec_stream *s,
				    unsigned int sample_index)
{
	return s && sample_index < s->demux.samples_count &&
		s->demux.samples[sample_index].sync;
}

int srgnvdec_stream_reset(struct srgnvdec_stream *s)
{
	if (!s || !s->decoder_open)
		return -1;
	startup_prefetch_stop(&s->prefetch);
	s->startup_prefix = 0;
	s->need_random_access = !s->live;

	/* 参考链从零重建,POC 基准跟着清 —— 但参数集要留:avcC/hvcC 不重解。 */
	if (s->info.codec == SRGNVDEC_STREAM_CODEC_H264) {
		h264_dpb_reset(&s->h264_dpb, s->on_screen_mask);
		h264_parser_reset_poc(&s->h264_parser);
	}
#if SRGNVDEC_HAVE_H265
	else {
		hevc_dpb_reset(&s->hevc_dpb, s->on_screen_mask);
		hevc_parser_reset_poc(&s->hevc_parser);
	}
#endif

	/*
	 * V4L2 队列刻意不动。cedrus 是无状态解码器,没有要冲掉的内部状态;而
	 * STREAMOFF 会连带清掉 CAPTURE buffer 上的时间戳,那正是驱动反查参考帧的
	 * 依据。
	 */
	return 0;
}

unsigned int srgnvdec_stream_sample_at_ms(const struct srgnvdec_stream *s,
					  uint32_t ms)
{
	unsigned int index = 0, i;
	int64_t target = (int64_t)ms * 1000;
	int64_t best = INT64_MIN;

	if (!s || !s->info.sample_count)
		return 0;
	for (i = 0; i < s->demux.samples_count; i++) {
		int64_t pts = s->demux.samples[i].pts_us;
		if (pts <= target && pts > best) {
			best = pts;
			index = i;
		}
	}
	return index;
}

int64_t srgnvdec_stream_sample_pts_us(const struct srgnvdec_stream *s,
				    unsigned int sample_index)
{
	if (!s || sample_index >= s->demux.samples_count)
		return -1;
	return s->demux.samples[sample_index].pts_us;
}

uint32_t srgnvdec_stream_sample_ms(const struct srgnvdec_stream *s,
				   unsigned int sample_index)
{
	int64_t pts = srgnvdec_stream_sample_pts_us(s, sample_index);
	return pts < 0 ? 0 : (uint64_t)pts / 1000 > UINT32_MAX ? UINT32_MAX :
		(uint32_t)(pts / 1000);
}

uint32_t srgnvdec_stream_duration_ms(const struct srgnvdec_stream *s)
{
	if (!s || s->info.duration_us <= 0)
		return 0;
	return (uint64_t)s->info.duration_us / 1000 > UINT32_MAX ? UINT32_MAX :
		(uint32_t)(s->info.duration_us / 1000);
}

unsigned int
srgnvdec_stream_sync_sample_at_or_before(const struct srgnvdec_stream *s,
					unsigned int sample_index)
{
	if (!s || !s->info.sample_count)
		return 0;
	if (sample_index >= s->demux.samples_count)
		sample_index = s->demux.samples_count - 1;
	while (sample_index > 0 && !s->demux.samples[sample_index].sync)
		sample_index--;
	return sample_index;
}

static int wait_for_slot(srgnvdec_stream_wait_fn wait_fn, void *wait_arg)
{
	if (!wait_fn || wait_fn(wait_arg) < 0)
		return SRGNVDEC_STREAM_AGAIN;
	return SRGNVDEC_STREAM_OK;
}

static void frame_timing(struct srgnvdec_stream *s, int slot)
{
	if (s->live)
		return;
	const struct mp4_sample *sample = &s->demux.samples[s->decoding_sample];
	int64_t end = sample->pts_us + sample->presentation_duration_us;
	int64_t pts = sample->pts_us;
	if (pts < s->demux.presentation_start_us)
		pts = s->demux.presentation_start_us;
	s->slot_pts[slot] = pts;
	s->slot_duration[slot] = sample->presentation_duration_us && end > pts ?
		end - pts : 0;
}

static int decode_h264(struct srgnvdec_stream *s, const uint8_t *au,
		       unsigned int au_size, srgnvdec_stream_wait_fn wait_fn,
		       void *wait_arg)
{
	unsigned int cursor = 0;
	struct nalu n;
	struct nalu vcl = { 0 };
	struct h264_slice_hdr hdr;
	struct h264_poc poc;
	struct vdec_h264_ctrls ctrl;
	bool have_hdr = false;
	uint64_t ts;
	unsigned int waits = 0;
	int slot;

	while (nalu_next_length_prefixed(au, au_size, s->demux.nal_length_size,
					 &cursor, &n)) {
		unsigned int type = nalu_h264_type(&n);

		if ((n.size < 2 && type != 10 && type != 11) || (n.data[0] & 0x80) || !type)
			return SRGNVDEC_STREAM_ERROR;
		if (type == H264_NAL_SPS || type == H264_NAL_PPS) {
			if (have_hdr)
				return SRGNVDEC_STREAM_ERROR;
			int rc = h264_parser_parse_param_nal(&s->h264_parser, &n);
			if (rc < 0)
				return rc;
		} else if (type == H264_NAL_SLICE || type == H264_NAL_IDR) {
			if (have_hdr)
				return SRGNVDEC_STREAM_UNSUPPORTED;
			if (h264_parser_parse_slice(&s->h264_parser, &n, &hdr) < 0)
				return SRGNVDEC_STREAM_ERROR;
			if (hdr.first_mb_in_slice || hdr.slice_type % 5 > H264_SLICE_I)
				return SRGNVDEC_STREAM_UNSUPPORTED;
			vcl = n;
			have_hdr = true;
		} else if (type < H264_NAL_SEI || type > 12)
			return SRGNVDEC_STREAM_UNSUPPORTED;
	}
	if (!au_size || cursor != au_size)
		return SRGNVDEC_STREAM_ERROR;
	if (!have_hdr)
		return SRGNVDEC_STREAM_ERROR;
	const struct h264_pps *pps = h264_parser_get_pps(&s->h264_parser, hdr.pic_parameter_set_id);
	const struct h264_sps *sps = h264_parser_get_sps(&s->h264_parser, pps->seq_parameter_set_id);
	struct srgnvdec_stream_info active = { 0 };
	int rc = h264_info(sps, &active);
	if (rc < 0)
		return rc;
	if (hdr.idr && (hdr.slice_type % 5 != H264_SLICE_I || !hdr.nal_ref_idc))
		return SRGNVDEC_STREAM_ERROR;
	if (s->need_random_access && !hdr.idr &&
	    (hdr.slice_type % 5 != H264_SLICE_I || !s->demux.samples[s->decoding_sample].sync))
		return SRGNVDEC_STREAM_UNSUPPORTED;
	if (!s->info.coded_width) {
		s->info = active;
		s->h264_log2_frame_num_minus4 = sps->log2_max_frame_num_minus4;
	}
	if (check_active_info(&s->info, &active) < 0 ||
	    sps->log2_max_frame_num_minus4 != s->h264_log2_frame_num_minus4)
		return SRGNVDEC_STREAM_UNSUPPORTED;
	if (!s->decoder_open)
		return SRGNVDEC_STREAM_OK;
	h264_parser_compute_poc(&s->h264_parser, &hdr, &poc);
	if (h264_parser_fill_controls(&s->h264_parser, &hdr, &poc, &ctrl) < 0)
		return SRGNVDEC_STREAM_ERROR;

	while ((slot = h264_dpb_begin_frame(&s->h264_dpb, &hdr, &poc,
					    &ts, &ctrl)) < 0) {
		int rc = wait_for_slot(wait_fn, wait_arg);

		if (rc != SRGNVDEC_STREAM_OK)
			return rc;
		if (++waits >= 100) {
			fprintf(stderr, "srgnvdec: no free H.264 capture slot\n");
			return SRGNVDEC_STREAM_ERROR;
		}
	}
	if (vdec_decode(&s->vdec, slot, ts, vcl.data, vcl.size, &ctrl) < 0) {
		h264_dpb_abort_frame(&s->h264_dpb);
		return SRGNVDEC_STREAM_ERROR;
	}
	h264_dpb_end_frame(&s->h264_dpb, &hdr);
	frame_timing(s, slot);
	return SRGNVDEC_STREAM_OK;
}

#if SRGNVDEC_HAVE_H265
static int decode_h265(struct srgnvdec_stream *s, const uint8_t *au,
		       unsigned int au_size, srgnvdec_stream_wait_fn wait_fn,
		       void *wait_arg)
{
	unsigned int cursor = 0;
	struct nalu n;
	struct nalu vcl = { 0 };
	struct hevc_slice_hdr hdr;
	struct vdec_h265_ctrls ctrl;
	const struct hevc_sps *sps;
	const struct hevc_pps *pps;
	bool have_hdr = false;
	uint64_t ts;
	unsigned int waits = 0;
	int slot;

	while (nalu_next_length_prefixed(au, au_size, s->demux.nal_length_size,
					 &cursor, &n)) {
		unsigned int type = nalu_h265_type(&n);

		int header_rc = hevc_check_nal_header(&n);
		if (header_rc < 0)
			return header_rc;
		if (n.size < 3 && type != HEVC_NAL_EOS && type != HEVC_NAL_EOB)
			return SRGNVDEC_STREAM_ERROR;
		if (type == HEVC_NAL_VPS || type == HEVC_NAL_SPS ||
		    type == HEVC_NAL_PPS) {
			if (have_hdr)
				return SRGNVDEC_STREAM_ERROR;
			int rc = hevc_parser_parse_param_nal(&s->hevc_parser, &n);
			if (rc < 0)
				return rc;
		} else if (hevc_nal_is_vcl(type)) {
			if ((type > HEVC_NAL_RASL_R && type < HEVC_NAL_BLA_W_LP) || type > HEVC_NAL_CRA_NUT)
				return SRGNVDEC_STREAM_UNSUPPORTED;
			if (have_hdr)
				return SRGNVDEC_STREAM_UNSUPPORTED;
			if (hevc_parser_parse_slice(&s->hevc_parser, &n, &hdr) < 0)
				return SRGNVDEC_STREAM_ERROR;
			if (!hdr.first_slice_segment_in_pic_flag)
				return SRGNVDEC_STREAM_UNSUPPORTED;
			vcl = n;
			have_hdr = true;
		} else if (type > HEVC_NAL_SEI_SUFFIX)
			return SRGNVDEC_STREAM_UNSUPPORTED;
	}
	if (!au_size || cursor != au_size)
		return SRGNVDEC_STREAM_ERROR;
	if (!have_hdr)
		return s->live ? SRGNVDEC_STREAM_SKIP : SRGNVDEC_STREAM_ERROR;

	sps = hevc_parser_sps_for_slice(&s->hevc_parser, &hdr);
	pps = hevc_parser_get_pps(&s->hevc_parser, hdr.pic_parameter_set_id);
	if (!sps || !pps)
		return SRGNVDEC_STREAM_ERROR;
	struct srgnvdec_stream_info active = { 0 };
	int rc = hevc_info(sps, &active);
	if (rc < 0)
		return rc;
	rc = check_hevc_picture(sps, pps, &hdr);
	if (rc < 0)
		return rc;
	if (hevc_nal_is_irap(hdr.nal_unit_type) && hdr.slice_type != HEVC_SLICE_I)
		return SRGNVDEC_STREAM_ERROR;
	if (s->need_random_access && !hevc_nal_is_irap(hdr.nal_unit_type))
		return SRGNVDEC_STREAM_UNSUPPORTED;
	if (!s->info.coded_width)
		s->info = active;
	if (check_active_info(&s->info, &active) < 0)
		return SRGNVDEC_STREAM_UNSUPPORTED;
	if (!s->decoder_open)
		return SRGNVDEC_STREAM_OK;
	if (hevc_parser_compute_poc(&s->hevc_parser, &hdr) < 0)
		return SRGNVDEC_STREAM_ERROR;
	while ((slot = hevc_dpb_begin_frame(&s->hevc_dpb, &hdr, &ts)) < 0) {
		int rc = wait_for_slot(wait_fn, wait_arg);

		if (rc != SRGNVDEC_STREAM_OK)
			return rc;
		if (++waits >= 100) {
			fprintf(stderr, "srgnvdec: no free HEVC capture slot\n");
			return SRGNVDEC_STREAM_ERROR;
		}
	}
	hevc_ctrls_fill(&ctrl, sps, pps, &hdr, vcl.size);
	hevc_ctrls_set_dpb(&ctrl, s->hevc_dpb.entries, s->hevc_dpb.n_entries,
			    &s->hevc_dpb.sets);
	hevc_ctrls_set_ref_lists(&ctrl, s->hevc_dpb.ref_list0,
				 s->hevc_dpb.n_ref_list0,
				 s->hevc_dpb.ref_list1,
				 s->hevc_dpb.n_ref_list1);
	if (vdec_decode(&s->vdec, slot, ts, vcl.data, vcl.size, &ctrl) < 0) {
		hevc_dpb_abort_frame(&s->hevc_dpb);
		return SRGNVDEC_STREAM_ERROR;
	}
	hevc_dpb_end_frame(&s->hevc_dpb, &hdr);
	if (!hdr.pic_output_flag)
		s->startup_prefix = 0;
	frame_timing(s, slot);
	return SRGNVDEC_STREAM_OK;
}

int srgnvdec_stream_decode_hevc_au(struct srgnvdec_stream *s,
				   const uint8_t *au, unsigned int size)
{
	if (!s || !s->live || !s->decoder_open || !au || !size)
		return SRGNVDEC_STREAM_ERROR;
	return decode_h265(s, au, size, NULL, NULL);
}
#endif

static int handle_au(struct srgnvdec_stream *s, const uint8_t *au,
		     unsigned int size, srgnvdec_stream_wait_fn wait_fn, void *wait_arg)
{
	if (s->info.codec == SRGNVDEC_STREAM_CODEC_H264)
		return decode_h264(s, au, size, wait_fn, wait_arg);
#if SRGNVDEC_HAVE_H265
	return decode_h265(s, au, size, wait_fn, wait_arg);
#else
	return SRGNVDEC_STREAM_UNSUPPORTED;
#endif
}

int srgnvdec_stream_decode_sample(struct srgnvdec_stream *s,
				  unsigned int sample_index,
				  srgnvdec_stream_wait_fn wait_fn,
				  void *wait_arg)
{
	const uint8_t *au;
	uint32_t size;
	int rc;

	if (!s || !s->decoder_open)
		return SRGNVDEC_STREAM_ERROR;
	if (s->prefetch.joinable && sample_index != s->decoding_sample + 1)
		startup_prefetch_stop(&s->prefetch);
	if (s->first_sample_cached && !sample_index) {
		au = s->demux.sample_buf;
		size = s->demux.samples[0].size;
		rc = MP4_OK;
	} else {
		rc = mp4_read_sample(&s->demux, sample_index, &au, &size);
	}
	s->first_sample_cached = false;
	if (rc != MP4_OK || !au) {
		startup_prefetch_stop(&s->prefetch);
		return rc == MP4_ERR_IO ? SRGNVDEC_STREAM_SOURCE_LOST : SRGNVDEC_STREAM_ERROR;
	}
	if (s->prefetch.armed || s->prefetch.joinable)
		startup_prefetch_after_read(&s->prefetch, &s->demux, sample_index);
	s->decoding_sample = sample_index;
	if (sample_index >= s->startup_prefix || sample_index != s->startup_decoded)
		s->startup_prefix = 0;

	rc = handle_au(s, au, size, wait_fn, wait_arg);
	if (rc == SRGNVDEC_STREAM_OK)
		s->need_random_access = false;
	if (rc != SRGNVDEC_STREAM_OK)
		s->startup_prefix = 0;
	else if (s->startup_prefix)
		s->startup_decoded++;
	if (rc < 0)
		startup_prefetch_stop(&s->prefetch);
	return rc;
}

int srgnvdec_stream_next_output(struct srgnvdec_stream *s, bool flush)
{
	if (!s)
		return -1;
	/* 这里的 flush 只跳过显示水位；参考帧和借给 DRM 的槽位仍由 DPB 管理。 */
	flush = flush || s->startup_prefix;
	if (s->info.codec == SRGNVDEC_STREAM_CODEC_H264)
		return h264_dpb_next_output(&s->h264_dpb, flush);
#if SRGNVDEC_HAVE_H265
	return hevc_dpb_next_output(&s->hevc_dpb, flush);
#else
	return -1;
#endif
}

static void stream_frame_lock(void *arg, int slot)
{
	struct srgnvdec_stream *s = arg;

	if (slot >= 0 && slot < 32)
		s->on_screen_mask |= 1u << (unsigned int)slot;
	if (s->info.codec == SRGNVDEC_STREAM_CODEC_H264) {
		h264_dpb_set_on_screen(&s->h264_dpb, slot, true);
		h264_dpb_mark_displayed(&s->h264_dpb, slot);
		return;
	}
#if SRGNVDEC_HAVE_H265
	hevc_dpb_set_on_screen(&s->hevc_dpb, slot, true);
	hevc_dpb_mark_displayed(&s->hevc_dpb, slot);
#endif
}

static void stream_frame_unlock(void *arg, int slot)
{
	struct srgnvdec_stream *s = arg;

	if (slot >= 0 && slot < 32)
		s->on_screen_mask &= ~(1u << (unsigned int)slot);
	if (s->info.codec == SRGNVDEC_STREAM_CODEC_H264) {
		h264_dpb_set_on_screen(&s->h264_dpb, slot, false);
		return;
	}
#if SRGNVDEC_HAVE_H265
	hevc_dpb_set_on_screen(&s->hevc_dpb, slot, false);
#endif
}

int srgnvdec_stream_attach_pp(struct srgnvdec_stream *s,
			      const struct vdec_transform *transform,
			      unsigned int output_buffers)
{
	struct vdec_dpb_ops ops;

	if (!s || !s->decoder_open || !transform)
		return -1;
	ops.lock = stream_frame_lock;
	ops.unlock = stream_frame_unlock;
	ops.arg = s;
	return vdec_pp_attach(&s->vdec, transform, s->info.display_width,
			      s->info.display_height, output_buffers, &ops);
}

struct vdec_frame *srgnvdec_stream_frame_acquire(struct srgnvdec_stream *s,
						 int dpb_slot)
{
	struct vdec_frame *frame;
	if (!s || dpb_slot < 0 || dpb_slot >= VDEC_PP_MAX_FRAMES)
		return NULL;
	frame = vdec_frame_acquire(&s->vdec, dpb_slot);
	if (frame) {
		frame->pts_us = s->slot_pts[dpb_slot];
		frame->duration_us = s->slot_duration[dpb_slot];
	}
	return frame;
}

void srgnvdec_stream_frame_release(struct srgnvdec_stream *s,
				   struct vdec_frame *frame)
{
	if (s && frame)
		vdec_frame_release(&s->vdec, frame);
}

unsigned int srgnvdec_stream_output_count(const struct srgnvdec_stream *s)
{
	return s ? vdec_out_count(&s->vdec) : 0;
}

int srgnvdec_stream_output_dmabuf(const struct srgnvdec_stream *s,
				  unsigned int index)
{
	return s ? vdec_out_dmabuf(&s->vdec, index) : -1;
}

void srgnvdec_stream_output_geom(const struct srgnvdec_stream *s,
				 struct vdec_out_geom *geom)
{
	if (s && geom)
		vdec_out_geom(&s->vdec, geom);
}

bool srgnvdec_stream_pp_enabled(const struct srgnvdec_stream *s)
{
	return s && s->vdec.pp.enabled;
}
