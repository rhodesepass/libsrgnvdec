#define _POSIX_C_SOURCE 200809L
#include "mp4_demux.h"

#include <assert.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct fadvise_call {
	int fd;
	off_t offset;
	off_t len;
	int advice;
};

static struct fadvise_call log_calls[256];
static unsigned int call_count;

int __real_posix_fadvise(int fd, off_t offset, off_t len, int advice);
int __wrap_posix_fadvise(int fd, off_t offset, off_t len, int advice)
{
	assert(call_count < sizeof(log_calls) / sizeof(log_calls[0]));
	log_calls[call_count++] = (struct fadvise_call){
		.fd = fd,
		.offset = offset,
		.len = len,
		.advice = advice,
	};
	return __real_posix_fadvise(fd, offset, len, advice);
}

static void put_u16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v >> 8);
	p[1] = (uint8_t)v;
}

static void put_u32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

static void put_tag(uint8_t *p, const char tag[4])
{
	memcpy(p, tag, 4);
}

/* Write a minimal valid single-track avc1 MP4 with fixed-size samples. */
static void write_test_mp4(const char *path, uint32_t sample_count,
			   uint32_t sample_size)
{
	enum {
		FTYP_SZ = 16,
		MVHD_SZ = 28,
		HDLR_SZ = 20,
		MDHD_SZ = 28,
		AVCC_SZ = 15,
		AVC1_SZ = 8 + 78 + AVCC_SZ,
		STSD_SZ = 16 + AVC1_SZ,
		STSZ_SZ = 20,
		STSC_SZ = 28,
		STCO_SZ = 20,
		STTS_SZ = 24,
		STBL_SZ = 8 + STSD_SZ + STSZ_SZ + STSC_SZ + STCO_SZ + STTS_SZ,
		MINF_SZ = 8 + STBL_SZ,
		MDIA_SZ = 8 + HDLR_SZ + MDHD_SZ + MINF_SZ,
		TRAK_SZ = 8 + MDIA_SZ,
		MOOV_SZ = 8 + MVHD_SZ + TRAK_SZ,
	};
	uint32_t mdat_payload = sample_count * sample_size;
	uint32_t mdat_sz = 8 + mdat_payload;
	uint8_t hdr[FTYP_SZ + 8] = { 0 };
	uint8_t moov[MOOV_SZ] = { 0 };

	put_u32(hdr, FTYP_SZ);
	put_tag(hdr + 4, "ftyp");
	put_tag(hdr + 8, "isom");
	put_u32(hdr + FTYP_SZ, mdat_sz);
	put_tag(hdr + FTYP_SZ + 4, "mdat");

	uint8_t *p = moov;
	put_u32(p, MOOV_SZ);
	put_tag(p + 4, "moov");
	p += 8;

	put_u32(p, MVHD_SZ);
	put_tag(p + 4, "mvhd");
	put_u32(p + 8 + 12, 1000);
	p += MVHD_SZ;

	put_u32(p, TRAK_SZ);
	put_tag(p + 4, "trak");
	p += 8;

	put_u32(p, MDIA_SZ);
	put_tag(p + 4, "mdia");
	p += 8;

	put_u32(p, HDLR_SZ);
	put_tag(p + 4, "hdlr");
	put_tag(p + 16, "vide");
	p += HDLR_SZ;

	put_u32(p, MDHD_SZ);
	put_tag(p + 4, "mdhd");
	put_u32(p + 8 + 12, 1000);
	p += MDHD_SZ;

	put_u32(p, MINF_SZ);
	put_tag(p + 4, "minf");
	p += 8;

	put_u32(p, STBL_SZ);
	put_tag(p + 4, "stbl");
	p += 8;

	put_u32(p, STSD_SZ);
	put_tag(p + 4, "stsd");
	put_u32(p + 12, 1);
	put_u32(p + 16, AVC1_SZ);
	put_tag(p + 20, "avc1");
	put_u16(p + 16 + 8 + 24, 320);
	put_u16(p + 16 + 8 + 26, 240);
	put_u32(p + 16 + 86, AVCC_SZ);
	put_tag(p + 16 + 90, "avcC");
	p[16 + 94] = 1;
	p[16 + 95] = 0x42;
	p[16 + 96] = 0x00;
	p[16 + 97] = 0x1e;
	p[16 + 98] = 0xff;
	p[16 + 99] = 0xe1;
	p[16 + 100] = 0x00;
	p += STSD_SZ;

	put_u32(p, STSZ_SZ);
	put_tag(p + 4, "stsz");
	put_u32(p + 12, sample_size);
	put_u32(p + 16, sample_count);
	p += STSZ_SZ;

	put_u32(p, STSC_SZ);
	put_tag(p + 4, "stsc");
	put_u32(p + 12, 1);
	put_u32(p + 16, 1);
	put_u32(p + 20, sample_count);
	put_u32(p + 24, 1);
	p += STSC_SZ;

	put_u32(p, STCO_SZ);
	put_tag(p + 4, "stco");
	put_u32(p + 12, 1);
	put_u32(p + 16, FTYP_SZ + 8);
	p += STCO_SZ;

	put_u32(p, STTS_SZ);
	put_tag(p + 4, "stts");
	put_u32(p + 12, 1);
	put_u32(p + 16, sample_count);
	put_u32(p + 20, 33);
	p += STTS_SZ;
	assert(p == moov + MOOV_SZ);

	FILE *f = fopen(path, "wb");
	assert(f);
	assert(fwrite(hdr, 1, sizeof(hdr), f) == sizeof(hdr));
	uint8_t *block = calloc(1, sample_size);
	assert(block);
	for (uint32_t i = 0; i < sample_count; i++) {
		block[0] = (uint8_t)i;
		assert(fwrite(block, 1, sample_size, f) == sample_size);
	}
	free(block);
	assert(fwrite(moov, 1, sizeof(moov), f) == sizeof(moov));
	assert(fclose(f) == 0);
}

static int dummy_guard(const struct mp4_demux *m, unsigned int index)
{
	(void)m;
	(void)index;
	return 0;
}

int main(void)
{
	enum {
		ALIGN = 256 * 1024,
		KEEP = 1024 * 1024,
		STEP = 512 * 1024,
		SAMPLE_SZ = 64 * 1024,
	};
	char small_path[] = "test_mp4_small_XXXXXX";
	char large_path[] = "test_mp4_large_XXXXXX";
	int fd1 = mkstemp(small_path);
	int fd2 = mkstemp(large_path);
	assert(fd1 >= 0 && fd2 >= 0);
	close(fd1);
	close(fd2);

	/* 1. Small file (<= 2 MiB): never evicts across loops or close. */
	write_test_mp4(small_path, 24, SAMPLE_SZ); /* 1.5 MiB mdat */
	call_count = 0;
	struct mp4_demux m;
	assert(mp4_open(&m, small_path) == MP4_OK);
	for (unsigned int loop = 0; loop < 2; loop++) {
		for (unsigned int i = 0; i < m.samples_count; i++) {
			const uint8_t *data = NULL;
			uint32_t sz = 0;
			assert(mp4_read_sample(&m, i, &data, &sz) == MP4_OK);
			assert(sz == SAMPLE_SZ && data[0] == (uint8_t)i);
		}
	}
	mp4_close(&m);
	assert(call_count == 0);

	/* 2. Large file (> 2 MiB): progressive sample_guard suppresses eviction. */
	write_test_mp4(large_path, 72, SAMPLE_SZ); /* 4.5 MiB mdat */
	mp4_set_sample_guard(dummy_guard);
	assert(mp4_open(&m, large_path) == MP4_OK);
	for (unsigned int i = 0; i < m.samples_count; i++)
		assert(mp4_read_sample(&m, i, NULL, NULL) == MP4_OK);
	mp4_close(&m);
	mp4_set_sample_guard(NULL);
	assert(call_count == 0);

	/* 3. Large file sequential read + loop wraparound preserves 1 MiB hot window. */
	assert(mp4_open(&m, large_path) == MP4_OK);
	off_t expected_next = 0;
	for (unsigned int i = 0; i < m.samples_count; i++) {
		unsigned int before = call_count;
		assert(mp4_read_sample(&m, i, NULL, NULL) == MP4_OK);
		uint64_t end = m.samples[i].offset + m.samples[i].size;
		if (end < KEEP + STEP) {
			assert(call_count == 0);
		} else if (call_count > before) {
			const struct fadvise_call *c = &log_calls[call_count - 1];
			assert(c->fd == m.fd);
			assert(c->advice == POSIX_FADV_DONTNEED);
			assert(c->offset == expected_next);
			assert(c->offset % ALIGN == 0 && c->len > 0 && c->len % ALIGN == 0);
			assert((uint64_t)(c->offset + c->len) + KEEP <= end);
			expected_next = c->offset + c->len;
		}
	}
	assert(call_count >= 5);
	uint64_t eof_end = m.samples[m.samples_count - 1].offset +
			   m.samples[m.samples_count - 1].size;
	/* Advance partial step then wrap to sample 0: flushes > 1 MiB prefix, keeps 1 MiB tail. */
	unsigned int before_wrap = call_count;
	assert(mp4_read_sample(&m, 0, NULL, NULL) == MP4_OK);
	if (call_count > before_wrap) {
		const struct fadvise_call *c = &log_calls[call_count - 1];
		assert(c->offset == expected_next);
		assert(c->offset % ALIGN == 0 && c->len > 0 && c->len % ALIGN == 0);
		assert((uint64_t)(c->offset + c->len) + KEEP <= eof_end);
		expected_next = c->offset + c->len;
	}
	assert(eof_end - (uint64_t)expected_next >= KEEP);
	assert(eof_end - (uint64_t)expected_next < KEEP + ALIGN);
	mp4_close(&m);

	/* 4. Dual-FD interleaved A/V: video leading audio by 768 KiB never evicts unread audio. */
	call_count = 0;
	struct mp4_demux video, audio;
	assert(mp4_open(&video, large_path) == MP4_OK);
	assert(mp4_open(&audio, large_path) == MP4_OK);
	const unsigned int lead_samples = (768 * 1024) / SAMPLE_SZ; /* 12 samples = 768 KiB */
	unsigned int a_idx = 0;
	for (unsigned int v_idx = 0; v_idx < video.samples_count; v_idx++) {
		assert(mp4_read_sample(&video, v_idx, NULL, NULL) == MP4_OK);
		if (v_idx >= lead_samples) {
			uint64_t a_off = audio.samples[a_idx].offset;
			for (unsigned int c = 0; c < call_count; c++)
				assert((uint64_t)(log_calls[c].offset + log_calls[c].len) <= a_off);
			assert(mp4_read_sample(&audio, a_idx, NULL, NULL) == MP4_OK);
			a_idx++;
		}
	}
	/* Video wraps to next loop before audio drains final 768 KiB tail! */
	assert(mp4_read_sample(&video, 0, NULL, NULL) == MP4_OK);
	for (; a_idx < audio.samples_count; a_idx++) {
		uint64_t a_off = audio.samples[a_idx].offset;
		for (unsigned int c = 0; c < call_count; c++)
			assert((uint64_t)(log_calls[c].offset + log_calls[c].len) <= a_off);
		assert(mp4_read_sample(&audio, a_idx, NULL, NULL) == MP4_OK);
	}
	mp4_close(&audio);
	mp4_close(&video);

	unlink(small_path);
	unlink(large_path);
	return 0;
}
