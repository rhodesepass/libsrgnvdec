#include "stream.h"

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
	unsigned int crop_x;
	unsigned int crop_y;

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
	crop_x = (sps->frame_crop_left_offset + sps->frame_crop_right_offset) *
		 crop_unit_x;
	crop_y = (sps->frame_crop_top_offset + sps->frame_crop_bottom_offset) *
		 crop_unit_y;
	if (crop_x >= coded_width || crop_y >= coded_height)
		return -1;

	*display_width -= crop_x;
	*display_height -= crop_y;
	return 0;
}

static int stream_open_h264(struct srgnvdec_stream *s)
{
	const struct h264_sps *sps = NULL;
	unsigned int i;

	h264_parser_init(&s->h264_parser);
	if (h264_parser_parse_avcc(&s->h264_parser, s->demux.extradata,
				   s->demux.extradata_size) < 0) {
		fprintf(stderr, "srgnvdec: invalid avcC\n");
		return -1;
	}
	for (i = 0; i < 32 && !sps; i++)
		sps = h264_parser_get_sps(&s->h264_parser, i);
	if (!sps || !sps->frame_mbs_only_flag) {
		fprintf(stderr, "srgnvdec: missing SPS or interlaced H.264\n");
		return -1;
	}

	s->info.codec = SRGNVDEC_STREAM_CODEC_H264;
	s->info.coded_width = (sps->pic_width_in_mbs_minus1 + 1) * 16;
	s->info.coded_height = (sps->pic_height_in_map_units_minus1 + 1) * 16;
	if (h264_display_size(sps, s->info.coded_width, s->info.coded_height,
			      &s->info.display_width,
			      &s->info.display_height) < 0) {
		fprintf(stderr, "srgnvdec: invalid H.264 crop\n");
		return -1;
	}

	s->info.max_ref_frames = sps->max_num_ref_frames ?
				 sps->max_num_ref_frames : 1;
	if (sps->vui_reorder_valid) {
		s->info.reorder_depth = sps->vui_max_num_reorder_frames;
		s->info.capture_buffers = sps->vui_max_dec_frame_buffering + 4;
	} else {
		s->info.reorder_depth = s->info.max_ref_frames <
			SRGNVDEC_FALLBACK_REORDER_DEPTH ?
			SRGNVDEC_FALLBACK_REORDER_DEPTH : s->info.max_ref_frames;
		s->info.capture_buffers = s->info.max_ref_frames +
			s->info.reorder_depth + 3;
	}
	s->info.capture_floor = 5;
	return 0;
}

#if SRGNVDEC_HAVE_H265
static int stream_open_h265(struct srgnvdec_stream *s, const uint8_t *hvcc,
			    unsigned int size)
{
	const struct hevc_sps *sps = NULL;
	unsigned int i;

	hevc_parser_init(&s->hevc_parser);
	if (hevc_parser_parse_hvcc(&s->hevc_parser, hvcc, size) < 0) {
		fprintf(stderr, "srgnvdec: invalid hvcC\n");
		return -1;
	}
	for (i = 0; i < HEVC_MAX_SPS_COUNT && !sps; i++)
		sps = hevc_parser_get_sps(&s->hevc_parser, (int)i);
	if (!sps) {
		fprintf(stderr, "srgnvdec: missing HEVC SPS\n");
		return -1;
	}
	if (sps->scaling_list_enabled_flag) {
		fprintf(stderr, "srgnvdec: HEVC scaling lists are unsupported\n");
		return -1;
	}
	if (sps->bit_depth_luma_minus8 || sps->bit_depth_chroma_minus8) {
		fprintf(stderr, "srgnvdec: only 8-bit HEVC is supported\n");
		return -1;
	}

	s->info.codec = SRGNVDEC_STREAM_CODEC_H265;
	s->info.coded_width = sps->pic_width_in_luma_samples;
	s->info.coded_height = sps->pic_height_in_luma_samples;
	hevc_sps_crop(sps, &s->info.display_width, &s->info.display_height);
	s->info.max_ref_frames = sps->max_dec_pic_buffering_minus1 + 1;
	s->info.reorder_depth = sps->max_num_reorder_pics;
	s->info.capture_buffers = s->info.max_ref_frames + 4;
	s->info.capture_floor = s->info.max_ref_frames + 2;
	if (s->info.capture_floor < 5)
		s->info.capture_floor = 5;
	return 0;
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
	if (stream_open_h265(s, hvcc, size) < 0) {
		free(s);
		*out = NULL;
		return -1;
	}
	return 0;
}
#endif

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
	if (mp4_open(&s->demux, path) < 0)
		goto error;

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

	s->info.sample_count = s->demux.samples_count;
	s->info.max_au_size = s->demux.max_sample_size;
	s->info.frame_duration_us = s->demux.frame_duration_us ?
				    s->demux.frame_duration_us : 33333;
	s->info.duration_us = s->demux.duration_us;
	*stream = s;
	if (info)
		*info = &s->info;
	return 0;

error:
	mp4_close(&s->demux);
	free(s);
	return -1;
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
	if (s->info.max_au_size > config->output_buffer_size) {
		fprintf(stderr, "srgnvdec: max AU %u exceeds output buffer %u\n",
			s->info.max_au_size, config->output_buffer_size);
		return -1;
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

	if (s->info.codec == SRGNVDEC_STREAM_CODEC_H264) {
		const struct h264_sps *sps = NULL;
		unsigned int max_frame_num;
		unsigned int i;

		for (i = 0; i < 32 && !sps; i++)
			sps = h264_parser_get_sps(&s->h264_parser, i);
		max_frame_num = 1U << (sps->log2_max_frame_num_minus4 + 4);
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
	unsigned int vcl_count = 0;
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

		if (type == H264_NAL_SPS || type == H264_NAL_PPS) {
			h264_parser_parse_param_nal(&s->h264_parser, &n);
		} else if (type == H264_NAL_SLICE || type == H264_NAL_IDR) {
			vcl_count++;
			if (have_hdr)
				continue;
			if (h264_parser_parse_slice(&s->h264_parser, &n, &hdr) < 0)
				return SRGNVDEC_STREAM_ERROR;
			h264_parser_compute_poc(&s->h264_parser, &hdr, &poc);
			vcl = n;
			have_hdr = true;
		}
	}
	if (!have_hdr)
		return SRGNVDEC_STREAM_SKIP;
	if (vcl_count > 1) {
		fprintf(stderr, "srgnvdec: H.264 AU has %u slices\n", vcl_count);
		return SRGNVDEC_STREAM_ERROR;
	}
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
	unsigned int vcl_count = 0;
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

		if (type == HEVC_NAL_VPS || type == HEVC_NAL_SPS ||
		    type == HEVC_NAL_PPS) {
			hevc_parser_parse_param_nal(&s->hevc_parser, &n);
		} else if (hevc_nal_is_vcl(type)) {
			vcl_count++;
			if (have_hdr)
				continue;
			if (hevc_parser_parse_slice(&s->hevc_parser, &n, &hdr) < 0)
				return SRGNVDEC_STREAM_ERROR;
			hevc_parser_compute_poc(&s->hevc_parser, &hdr);
			vcl = n;
			have_hdr = true;
		}
	}
	if (!have_hdr)
		return SRGNVDEC_STREAM_SKIP;
	if (vcl_count > 1) {
		fprintf(stderr, "srgnvdec: HEVC AU has %u slices\n", vcl_count);
		return SRGNVDEC_STREAM_ERROR;
	}

	sps = hevc_parser_sps_for_slice(&s->hevc_parser, &hdr);
	pps = hevc_parser_get_pps(&s->hevc_parser, hdr.pic_parameter_set_id);
	if (!sps || !pps)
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
	rc = mp4_read_sample(&s->demux, sample_index, &au, &size);
	if (rc == MP4_ERR_IO)
		return SRGNVDEC_STREAM_SOURCE_LOST;
	if (rc != MP4_OK || !au)
		return SRGNVDEC_STREAM_ERROR;
	s->decoding_sample = sample_index;

	if (s->info.codec == SRGNVDEC_STREAM_CODEC_H264)
		return decode_h264(s, au, size, wait_fn, wait_arg);
#if SRGNVDEC_HAVE_H265
	return decode_h265(s, au, size, wait_fn, wait_arg);
#else
	return SRGNVDEC_STREAM_ERROR;
#endif
}

int srgnvdec_stream_next_output(struct srgnvdec_stream *s, bool flush)
{
	if (!s)
		return -1;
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
