/*
 * H.265/HEVC 参数集与 slice segment header 解析。
 *
 * 只解 stateless 解码器要往控制集里填的东西，不碰 CTU 层。产出的结构体是中立
 * 的(不含任何 v4l2_ 类型)，转成控制集是 hevc_ctrls_*.c 的事 —— 与 H.264 那侧
 * 同样的分层。
 *
 * 与 H.264 的几处关键差异，改这里之前先看清楚：
 *   - NAL 头 2 字节(type = (data[0] >> 1) & 0x3f)，不是 1 字节。
 *   - 参考图像集是**显式**的 RPS(short/long term)，不是 H.264 的滑窗 + MMCO。
 *     RPS 要么在 SPS 里预置一组、slice 里给个索引，要么 slice 里现写一份。
 *   - 驱动要 slice header 的**比特长度**和数据起始字节偏移(bit_size /
 *     data_byte_offset)，所以解析全程要能报告当前比特位置，emulation
 *     prevention 字节也要算进去。
 */

#ifndef _SRGNVDEC_HEVC_PARSER_H_
#define _SRGNVDEC_HEVC_PARSER_H_

#include <stdbool.h>
#include <stdint.h>

#include "nalu.h"

/* NAL unit types (H.265 Table 7-1) */
enum {
	HEVC_NAL_TRAIL_N	= 0,
	HEVC_NAL_TRAIL_R	= 1,
	HEVC_NAL_TSA_N		= 2,
	HEVC_NAL_TSA_R		= 3,
	HEVC_NAL_STSA_N		= 4,
	HEVC_NAL_STSA_R		= 5,
	HEVC_NAL_RADL_N		= 6,
	HEVC_NAL_RADL_R		= 7,
	HEVC_NAL_RASL_N		= 8,
	HEVC_NAL_RASL_R		= 9,
	HEVC_NAL_BLA_W_LP	= 16,
	HEVC_NAL_BLA_W_RADL	= 17,
	HEVC_NAL_BLA_N_LP	= 18,
	HEVC_NAL_IDR_W_RADL	= 19,
	HEVC_NAL_IDR_N_LP	= 20,
	HEVC_NAL_CRA_NUT	= 21,
	HEVC_NAL_VPS		= 32,
	HEVC_NAL_SPS		= 33,
	HEVC_NAL_PPS		= 34,
	HEVC_NAL_AUD		= 35,
	HEVC_NAL_EOS		= 36,
	HEVC_NAL_EOB		= 37,
	HEVC_NAL_FD		= 38,
	HEVC_NAL_SEI_PREFIX	= 39,
	HEVC_NAL_SEI_SUFFIX	= 40,
};

static inline bool hevc_nal_is_vcl(unsigned int t)	{ return t <= 31; }
static inline bool hevc_nal_is_irap(unsigned int t)	{ return t >= 16 && t <= 23; }
static inline bool hevc_nal_is_idr(unsigned int t)
{
	return t == HEVC_NAL_IDR_W_RADL || t == HEVC_NAL_IDR_N_LP;
}
/* BLA 和 CRA 都会重置 POC 基准，但 IDR 之外还要区分 NoRaslOutputFlag */
static inline bool hevc_nal_is_bla(unsigned int t)
{
	return t >= HEVC_NAL_BLA_W_LP && t <= HEVC_NAL_BLA_N_LP;
}

/* slice_type (H.265 7.4.7.1) */
enum {
	HEVC_SLICE_B = 0,
	HEVC_SLICE_P = 1,
	HEVC_SLICE_I = 2,
};

#define HEVC_MAX_VPS_COUNT		16
#define HEVC_MAX_SPS_COUNT		16
#define HEVC_MAX_PPS_COUNT		64
#define HEVC_MAX_ST_RPS			65	/* SPS 里最多 64 组 + slice 现写的那组 */
#define HEVC_MAX_REFS			16	/* == V4L2_HEVC_DPB_ENTRIES_NUM_MAX */
#define HEVC_MAX_DPB_SIZE		16
/* PPS 控制里的 tile 数组上限，照 uapi 定死 */
#define HEVC_MAX_TILE_COLUMNS		20
#define HEVC_MAX_TILE_ROWS		22
/* 与 cedrus 的控制 dims 一致：每 slice 最多 256 个入口点 */
#define HEVC_MAX_ENTRY_POINTS		256

/*
 * 短期参考图像集 (7.4.8)。S0 = POC 比当前小的(before)，S1 = 比当前大的(after)。
 * 语法上可以「照抄前一组再改」(inter_ref_pic_set_prediction)，这里存的是展开
 * 后的绝对值,调用方不必再推。
 */
struct hevc_st_rps {
	uint8_t	num_negative_pics;
	uint8_t	num_positive_pics;
	int32_t	delta_poc_s0[HEVC_MAX_REFS];	/* 递减(负向)，相对当前帧 POC */
	int32_t	delta_poc_s1[HEVC_MAX_REFS];	/* 递增(正向) */
	bool	used_by_curr_pic_s0[HEVC_MAX_REFS];
	bool	used_by_curr_pic_s1[HEVC_MAX_REFS];
};

static inline unsigned int hevc_st_rps_num_delta_pocs(const struct hevc_st_rps *r)
{
	return (unsigned int)r->num_negative_pics + r->num_positive_pics;
}

struct hevc_sps {
	bool		valid;

	uint8_t		video_parameter_set_id;
	uint8_t		seq_parameter_set_id;
	uint8_t		max_sub_layers_minus1;
	uint8_t		chroma_format_idc;
	bool		separate_colour_plane_flag;

	uint16_t	pic_width_in_luma_samples;
	uint16_t	pic_height_in_luma_samples;

	/* conformance window，单位是 chroma 采样，换算见 hevc_sps_crop() */
	bool		conformance_window_flag;
	uint32_t	conf_win_left_offset, conf_win_right_offset;
	uint32_t	conf_win_top_offset, conf_win_bottom_offset;

	uint8_t		bit_depth_luma_minus8;
	uint8_t		bit_depth_chroma_minus8;
	uint8_t		log2_max_pic_order_cnt_lsb_minus4;

	uint8_t		max_dec_pic_buffering_minus1;	/* 最高子层那个 */
	uint8_t		max_num_reorder_pics;
	uint8_t		max_latency_increase_plus1;

	uint8_t		log2_min_luma_coding_block_size_minus3;
	uint8_t		log2_diff_max_min_luma_coding_block_size;
	uint8_t		log2_min_luma_transform_block_size_minus2;
	uint8_t		log2_diff_max_min_luma_transform_block_size;
	uint8_t		max_transform_hierarchy_depth_inter;
	uint8_t		max_transform_hierarchy_depth_intra;

	bool		scaling_list_enabled_flag;
	bool		sps_scaling_list_data_present_flag;
	bool		amp_enabled_flag;
	bool		sample_adaptive_offset_enabled_flag;

	bool		pcm_enabled_flag;
	uint8_t		pcm_sample_bit_depth_luma_minus1;
	uint8_t		pcm_sample_bit_depth_chroma_minus1;
	uint8_t		log2_min_pcm_luma_coding_block_size_minus3;
	uint8_t		log2_diff_max_min_pcm_luma_coding_block_size;
	bool		pcm_loop_filter_disabled_flag;

	uint8_t		num_short_term_ref_pic_sets;
	struct hevc_st_rps st_rps[HEVC_MAX_ST_RPS];

	bool		long_term_ref_pics_present_flag;
	uint8_t		num_long_term_ref_pics_sps;
	uint16_t	lt_ref_pic_poc_lsb_sps[32];
	bool		used_by_curr_pic_lt_sps_flag[32];

	bool		temporal_mvp_enabled_flag;
	bool		strong_intra_smoothing_enabled_flag;

	/* 派生量，省得调用方到处重算 */
	uint8_t		ctb_log2_size_y;	/* CtbLog2SizeY */
	uint32_t	pic_width_in_ctbs_y;
	uint32_t	pic_height_in_ctbs_y;
	uint32_t	pic_size_in_ctbs_y;
};

struct hevc_pps {
	bool		valid;

	uint8_t		pic_parameter_set_id;
	uint8_t		seq_parameter_set_id;

	bool		dependent_slice_segments_enabled_flag;
	bool		output_flag_present_flag;
	uint8_t		num_extra_slice_header_bits;
	bool		sign_data_hiding_enabled_flag;
	bool		cabac_init_present_flag;
	uint8_t		num_ref_idx_l0_default_active_minus1;
	uint8_t		num_ref_idx_l1_default_active_minus1;
	int8_t		init_qp_minus26;
	bool		constrained_intra_pred_flag;
	bool		transform_skip_enabled_flag;
	bool		cu_qp_delta_enabled_flag;
	uint8_t		diff_cu_qp_delta_depth;
	int8_t		cb_qp_offset;
	int8_t		cr_qp_offset;
	bool		slice_chroma_qp_offsets_present_flag;
	bool		weighted_pred_flag;
	bool		weighted_bipred_flag;
	bool		transquant_bypass_enabled_flag;
	bool		tiles_enabled_flag;
	bool		entropy_coding_sync_enabled_flag;

	uint8_t		num_tile_columns_minus1;
	uint8_t		num_tile_rows_minus1;
	bool		uniform_spacing_flag;
	uint8_t		column_width_minus1[HEVC_MAX_TILE_COLUMNS];
	uint8_t		row_height_minus1[HEVC_MAX_TILE_ROWS];
	bool		loop_filter_across_tiles_enabled_flag;

	bool		pps_loop_filter_across_slices_enabled_flag;
	bool		deblocking_filter_control_present_flag;
	bool		deblocking_filter_override_enabled_flag;
	bool		pps_deblocking_filter_disabled_flag;
	int8_t		pps_beta_offset_div2;
	int8_t		pps_tc_offset_div2;

	bool		pps_scaling_list_data_present_flag;
	bool		lists_modification_present_flag;
	uint8_t		log2_parallel_merge_level_minus2;
	bool		slice_segment_header_extension_present_flag;
};

/* 参考列表修改 (7.3.6.2)；只在 lists_modification_present_flag 时出现 */
struct hevc_ref_pic_list_mod {
	bool		ref_pic_list_modification_flag_l0;
	bool		ref_pic_list_modification_flag_l1;
	uint8_t		list_entry_l0[HEVC_MAX_REFS];
	uint8_t		list_entry_l1[HEVC_MAX_REFS];
};

/* 加权预测表 (7.3.6.3)。字段命名与 uapi 对齐，直接搬。 */
struct hevc_pred_weight_table {
	uint8_t		luma_log2_weight_denom;
	int8_t		delta_chroma_log2_weight_denom;
	int8_t		delta_luma_weight_l0[HEVC_MAX_REFS];
	int8_t		luma_offset_l0[HEVC_MAX_REFS];
	int8_t		delta_chroma_weight_l0[HEVC_MAX_REFS][2];
	int8_t		chroma_offset_l0[HEVC_MAX_REFS][2];
	int8_t		delta_luma_weight_l1[HEVC_MAX_REFS];
	int8_t		luma_offset_l1[HEVC_MAX_REFS];
	int8_t		delta_chroma_weight_l1[HEVC_MAX_REFS][2];
	int8_t		chroma_offset_l1[HEVC_MAX_REFS][2];
};

struct hevc_slice_hdr {
	uint8_t		nal_unit_type;
	uint8_t		nuh_temporal_id_plus1;

	bool		first_slice_segment_in_pic_flag;
	bool		no_output_of_prior_pics_flag;
	uint8_t		pic_parameter_set_id;
	bool		dependent_slice_segment_flag;
	uint32_t	slice_segment_addr;

	uint8_t		slice_type;
	bool		pic_output_flag;
	uint8_t		colour_plane_id;

	/* POC */
	uint16_t	pic_order_cnt_lsb;
	uint16_t	poc_lsb_mask;
	int32_t		poc;		/* PicOrderCntVal，由 hevc_compute_poc 填 */

	/* 短期 RPS：要么用 SPS 里第 idx 组，要么 slice 里现写(存进 rps) */
	bool		short_term_ref_pic_set_sps_flag;
	uint8_t		short_term_ref_pic_set_idx;
	struct hevc_st_rps rps;		/* 展开后的当前帧 RPS(两种来源统一到这里) */
	uint16_t	short_term_ref_pic_set_size;	/* 比特数，0 = 来自 SPS */
	uint8_t		num_delta_pocs_of_ref_rps_idx;

	/*
	 * 长期参考。完整 POC 要当前帧的 POC 才能合成(8.3.2)，而 POC 在
	 * hevc_parser_compute_poc() 里才算出来 —— 所以这里先存语法原值，
	 * lt_poc[] 由 compute_poc 回填。
	 */
	uint8_t		num_long_term_sps;
	uint8_t		num_long_term_pics;
	uint16_t	lt_poc_lsb[HEVC_MAX_REFS];
	bool		lt_msb_present[HEVC_MAX_REFS];
	uint32_t	lt_msb_cycle[HEVC_MAX_REFS];	/* 已按 7.4.7.1 累加 */
	int32_t		lt_poc[HEVC_MAX_REFS];		/* compute_poc 回填 */
	bool		lt_used_by_curr_pic[HEVC_MAX_REFS];
	uint16_t	long_term_ref_pic_set_size;	/* 比特数 */

	bool		temporal_mvp_enabled_flag;

	bool		slice_sao_luma_flag;
	bool		slice_sao_chroma_flag;

	uint8_t		num_ref_idx_l0_active_minus1;
	uint8_t		num_ref_idx_l1_active_minus1;
	struct hevc_ref_pic_list_mod rplm;
	bool		mvd_l1_zero_flag;
	bool		cabac_init_flag;
	bool		collocated_from_l0_flag;
	uint8_t		collocated_ref_idx;
	struct hevc_pred_weight_table pwt;
	uint8_t		five_minus_max_num_merge_cand;
	bool		use_integer_mv_flag;

	int8_t		slice_qp_delta;
	int8_t		slice_cb_qp_offset;
	int8_t		slice_cr_qp_offset;
	int8_t		slice_act_y_qp_offset;
	int8_t		slice_act_cb_qp_offset;
	int8_t		slice_act_cr_qp_offset;
	bool		cu_chroma_qp_offset_enabled_flag;

	bool		deblocking_filter_override_flag;
	bool		slice_deblocking_filter_disabled_flag;
	int8_t		slice_beta_offset_div2;
	int8_t		slice_tc_offset_div2;
	bool		slice_loop_filter_across_slices_enabled_flag;

	/*
	 * WPP(entropy_coding_sync)或 tiles 时每个子流的字节数
	 * (= entry_point_offset_minus1[i] + 1)。必须原样交给驱动 —— 它会拿
	 * 元素个数跟 num_entry_point_offsets 对账，对不上是 -ERANGE。
	 */
	uint32_t	num_entry_point_offsets;
	uint32_t	entry_point_offset[HEVC_MAX_ENTRY_POINTS];

	/*
	 * 驱动要这两个：整个 slice segment header 的比特长度，和 slice 数据
	 * 相对 NAL 起点的字节偏移。都按**含 emulation prevention 字节**的原始
	 * 字节流计，因为提交给硬件的就是原始 NAL。
	 */
	uint32_t	header_bit_size;
	uint32_t	data_byte_offset;
	uint32_t	n_emulation_prevention_bytes;
};

struct hevc_parser {
	struct hevc_sps sps[HEVC_MAX_SPS_COUNT];
	struct hevc_pps pps[HEVC_MAX_PPS_COUNT];

	/* POC 状态，跨帧保持；IRAP with NoRaslOutputFlag 时复位 */
	int32_t		prev_tid0_poc_lsb;
	int32_t		prev_tid0_poc_msb;
	bool		poc_seeded;
	uint8_t		vps_sub_layers[HEVC_MAX_VPS_COUNT]; /* 0 表示尚未登记 */
};

void hevc_parser_init(struct hevc_parser *p);
bool hevc_parser_has_vps(const struct hevc_parser *p, const struct hevc_sps *sps);

/*
 * 丢掉跨帧的 POC 状态，保留已登记的 VPS/SPS/PPS。给 seek 用：hvcC 带来的参数集
 * 不能重解，但 prev_tid0_* 指的已不是解码序上的前一张图。poc_seeded 一并清掉，
 * 落点是 CRA 时按 NoRaslOutputFlag=1 处理(断点后无可用参考)。
 */
void hevc_parser_reset_poc(struct hevc_parser *p);

/*
 * 从 hvcC (ISO/IEC 14496-15 HEVCDecoderConfigurationRecord) 里取出并解析
 * VPS/SPS/PPS 数组。返回 0 成功。
 */
int hevc_parser_parse_hvcc(struct hevc_parser *p, const uint8_t *data,
			   unsigned int size);

static inline int hevc_check_nal_header(const struct nalu *n)
{
	if (n->size < 2 || (n->data[0] & 0x80) || !(n->data[1] & 7))
		return -1;
	if ((n->data[0] & 1) || (n->data[1] & 0xf8))
		return SRGNVDEC_PARSE_UNSUPPORTED;
	return 0;
}

/* 解析一个 VPS/SPS/PPS NAL(带 2 字节 NAL 头)。返回 0 成功。 */
int hevc_parser_parse_param_nal(struct hevc_parser *p, const struct nalu *n);

/* 解析一个 VCL NAL 的 slice segment header。返回 0 成功。 */
int hevc_parser_parse_slice(struct hevc_parser *p, const struct nalu *n,
			    struct hevc_slice_hdr *out);

/*
 * 算 PicOrderCntVal 并更新解析器的 POC 状态。必须按解码序对每个 VCL NAL 调用
 * 一次(且只调一次)，就在 parse_slice 之后。
 */
int hevc_parser_compute_poc(struct hevc_parser *p, struct hevc_slice_hdr *h);

const struct hevc_sps *hevc_parser_get_sps(const struct hevc_parser *p, int id);
const struct hevc_pps *hevc_parser_get_pps(const struct hevc_parser *p, int id);
/* 当前 slice 生效的 SPS(经 PPS 间接)；找不到返回 NULL */
const struct hevc_sps *hevc_parser_sps_for_slice(const struct hevc_parser *p,
						 const struct hevc_slice_hdr *h);

/* conformance window 换算成可见尺寸(像素) */
void hevc_sps_crop(const struct hevc_sps *sps, unsigned int *w, unsigned int *h);

#endif /* _SRGNVDEC_HEVC_PARSER_H_ */
