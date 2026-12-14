#include <assert.h>
#include <stdint.h>
#include <srgnvdec/stream.h>

int main(void)
{
	struct srgnvdec_stream_info info = {
		.codec = SRGNVDEC_STREAM_CODEC_H264,
		.coded_width = 320, .coded_height = 176,
		.mv_bytes_per_capture = 20 * 11 * 32,
	};
	uint64_t bytes;
	/* 320x176 在 CAPTURE 端是 320x192，MV 列仍按 20x11 MB。 */
	assert(!srgnvdec_d1s_estimate_dma_bytes(&info, 5, 2, 16385, 0, &bytes));
	assert(bytes == (132 + 32 + 5 * (92 + 8) + 2 * 20) * 1024);
	assert(!srgnvdec_d1s_estimate_dma_bytes(&info, 5, 2, 16385, 3, &bytes));
	assert(bytes == (132 + 32 + 5 * (92 + 8) + 2 * 20 + 3 * 92) * 1024);
	info.codec = SRGNVDEC_STREAM_CODEC_H265;
	info.mv_bytes_per_capture = 5 * 3 * 160 + 1024;
	assert(!srgnvdec_d1s_estimate_dma_bytes(&info, 5, 1, 4096, 0, &bytes));
	assert(bytes == (796 + 4 + 5 * (92 + 4) + 4) * 1024);
	info.mv_bytes_per_capture = 10 * 6 * 160 + 1024;
	assert(!srgnvdec_d1s_estimate_dma_bytes(&info, 5, 1, 4096, 0, &bytes));
	assert(bytes == (796 + 4 + 5 * (92 + 12) + 4) * 1024);
	info.codec = SRGNVDEC_STREAM_CODEC_H264;
	info.coded_width = 4096;
	info.coded_height = 2304;
	info.mv_bytes_per_capture = 256 * 144 * 64;
	assert(!srgnvdec_d1s_estimate_dma_bytes(&info, 32, 4, UINT32_MAX, 32, &bytes));
	assert(bytes == (18 * 16 + 288 + 32 + 48 + 40 + 64 * 13824 + 32 * 2304) *
		UINT64_C(1024) + 4 * (UINT64_C(1) << 32));
	assert(srgnvdec_d1s_estimate_dma_bytes(&info, 33, 1, 4096, 0, &bytes) < 0);
	assert(srgnvdec_d1s_estimate_dma_bytes(&info, 5, 5, 4096, 0, &bytes) < 0);
	info.coded_width++;
	assert(srgnvdec_d1s_estimate_dma_bytes(&info, 5, 1, 4096, 0, &bytes) < 0);
	return 0;
}
