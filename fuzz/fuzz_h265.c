/*
 * H.265 参数集/切片头解析 + DPB + 控制填充 fuzz target。对称于 fuzz_h264.c。
 *
 * 输入约定: 第 1 字节低 2 位是 len_size(1..4)，其余为若干 NAL。前 64 字节
 * 另喂一遍 hvcC 解析(容错路径)。slice 解析成功就走完 srgnvdec_play 的真实
 * 序列: compute_poc → dpb begin → ctrls fill/set_dpb/set_ref_lists →
 * dpb end → next_output，让 RPS 展开和槽位回收也吃到畸形输入。
 */
#include "srgnvdec/hevc_parser.h"
#include "srgnvdec/hevc_dpb.h"
#include "srgnvdec/hevc_ctrls.h"
#include "srgnvdec/nalu.h"

#include <stdlib.h>
#include <string.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	if (size < 2)
		return 0;

	unsigned int len_size = (data[0] & 0x3) + 1;	/* 1..4 */
	const uint8_t *au = data + 1;
	unsigned int au_size = (unsigned int)(size - 1);

	struct hevc_parser p;
	struct hevc_dpb dpb;

	hevc_parser_init(&p);
	hevc_parser_parse_hvcc(&p, au, au_size < 64 ? au_size : 64);
	hevc_dpb_init(&dpb, 9, 6, 4);

	struct nalu n;
	unsigned int cursor = 0;
	while (nalu_next_length_prefixed(au, au_size, len_size, &cursor, &n)) {
		unsigned int t = nalu_h265_type(&n);

		if (t == HEVC_NAL_VPS || t == HEVC_NAL_SPS ||
		    t == HEVC_NAL_PPS) {
			hevc_parser_parse_param_nal(&p, &n);
			continue;
		}
		if (!hevc_nal_is_vcl(t))
			continue;

		struct hevc_slice_hdr hdr;
		memset(&hdr, 0, sizeof(hdr));
		if (hevc_parser_parse_slice(&p, &n, &hdr) < 0)
			continue;
		if (hevc_parser_compute_poc(&p, &hdr) < 0)
			continue;

		const struct hevc_sps *sps = hevc_parser_sps_for_slice(&p, &hdr);
		const struct hevc_pps *pps =
			hevc_parser_get_pps(&p, hdr.pic_parameter_set_id);
		if (!sps || !pps)
			continue;

		uint64_t ts;
		if (hevc_dpb_begin_frame(&dpb, &hdr, &ts) < 0)
			continue;

		struct vdec_h265_ctrls ctrl;
		hevc_ctrls_fill(&ctrl, sps, pps, &hdr, n.size);
		hevc_ctrls_set_dpb(&ctrl, dpb.entries, dpb.n_entries, &dpb.sets);
		hevc_ctrls_set_ref_lists(&ctrl, dpb.ref_list0, dpb.n_ref_list0,
					 dpb.ref_list1, dpb.n_ref_list1);
		hevc_ctrls_dyn_size(&ctrl, 0);

		hevc_dpb_end_frame(&dpb, &hdr);

		int out;
		while ((out = hevc_dpb_next_output(&dpb, false)) >= 0)
			hevc_dpb_mark_displayed(&dpb, out);
	}

	int out;
	while ((out = hevc_dpb_next_output(&dpb, true)) >= 0)
		hevc_dpb_mark_displayed(&dpb, out);

	return 0;
}
