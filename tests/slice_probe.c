#include <srgnvdec/h264_parser.h>
#if SRGNVDEC_HAVE_H265
#include <srgnvdec/hevc_parser.h>
#endif

static struct h264_parser avc;
#if SRGNVDEC_HAVE_H265
static struct hevc_parser hevc;
#endif

void reset_parsers(void)
{
	h264_parser_init(&avc);
#if SRGNVDEC_HAVE_H265
	hevc_parser_init(&hevc);
#endif
}

int parse_config(int is_hevc, const uint8_t *buf, unsigned int size)
{
	if (!is_hevc)
		return h264_parser_parse_avcc(&avc, buf, size);
#if SRGNVDEC_HAVE_H265
	return hevc_parser_parse_hvcc(&hevc, buf, size);
#else
	return -1;
#endif
}

int split_nal(const uint8_t *buf, unsigned int size, unsigned int prefix,
	      unsigned int *cursor, unsigned int *offset, unsigned int *length)
{
	struct nalu n;
	bool ok = prefix ? nalu_next_length_prefixed(buf, size, prefix, cursor, &n) :
			   nalu_next_annexb(buf, size, cursor, &n);
	if (ok) {
		*offset = n.data - buf;
		*length = n.size;
	}
	return ok;
}

int parse_nal(int is_hevc, const uint8_t *buf, unsigned int size,
	      unsigned int *slice_addr, unsigned int *slice_type)
{
	struct nalu n = { buf, size };

	if (!is_hevc) {
		struct h264_slice_hdr h;
		unsigned int type = nalu_h264_type(&n);

		if (type == H264_NAL_SPS || type == H264_NAL_PPS)
			return h264_parser_parse_param_nal(&avc, &n);
		if (type != H264_NAL_IDR && type != H264_NAL_SLICE)
			return 0;
		if (h264_parser_parse_slice(&avc, &n, &h) < 0)
			return -1;
		*slice_addr = h.first_mb_in_slice;
		*slice_type = h.slice_type % 5;
		return 1;
	}
#if SRGNVDEC_HAVE_H265
	struct hevc_slice_hdr h;
	unsigned int type = nalu_h265_type(&n);

	if (type == HEVC_NAL_VPS || type == HEVC_NAL_SPS || type == HEVC_NAL_PPS)
		return hevc_parser_parse_param_nal(&hevc, &n);
	if (!hevc_nal_is_vcl(type))
		return 0;
	if (hevc_parser_parse_slice(&hevc, &n, &h) < 0)
		return -1;
	*slice_addr = h.slice_segment_addr;
	*slice_type = h.slice_type;
	return 1;
#else
	return -1;
#endif
}
