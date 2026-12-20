/*
 * Minimal ISO-BMFF (MP4) demuxer. See mp4_demux.h.
 */

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "mp4_demux.h"

#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define FOURCC(a, b, c, d) \
	(((uint32_t)(a) << 24) | ((uint32_t)(b) << 16) | \
	 ((uint32_t)(c) << 8) | (uint32_t)(d))

/* Sanity caps so a corrupt/hostile stsz/avcC can't drive a huge malloc at
 * open on a tight-RAM target. The decoder enforces its own (smaller) sample
 * limit afterwards; these are just the "don't OOM the box" ceilings. */
#define MP4_MAX_SAMPLE_SIZE   (4u * 1024 * 1024)
#define MP4_MAX_EXTRADATA     (64u * 1024)
#ifndef MP4_TRACK_BUDGET
#define MP4_TRACK_BUDGET      (4u * 1024 * 1024)
#endif

/* 短循环素材留在页缓存中免除重复读闪存；大文件顺序播放只保留最近 1 MiB 热窗口，
 * 既防止长视频页缓存把小内存设备的匿名堆挤进 zram，也为同文件双 fd 交错读取的
 * 落后音轨和回绕收尾留出共享页余量。淘汰边界按 256 KiB 对齐，避免截断内核预读的
 * 大尺寸 folio（POSIX_FADV_DONTNEED 会跳过跨边界的部分 folio）。渐进式
 * sample_guard 流由外部自行回收。 */
#define MP4_CACHE_ALIGN_BYTES    (256ULL * 1024)
#define MP4_CACHE_EVICT_MIN_FILE (2ULL * 1024 * 1024)
#define MP4_CACHE_KEEP_BYTES     (1ULL * 1024 * 1024)
#define MP4_CACHE_EVICT_STEP     (512ULL * 1024)
#define MP4_CACHE_MAX_GAP        (MP4_CACHE_KEEP_BYTES + MP4_CACHE_EVICT_STEP)

static mp4_sample_guard sample_guard;

static void mp4_drop_cache_range(int fd, uint64_t start, uint64_t end)
{
#if defined(POSIX_FADV_DONTNEED)
	if (fd >= 0 && end > start && end <= (uint64_t)PTRDIFF_MAX)
		(void)posix_fadvise(fd, (off_t)start, (off_t)(end - start),
				    POSIX_FADV_DONTNEED);
#else
	(void)fd;
	(void)start;
	(void)end;
#endif
}

static void mp4_evict_behind(struct mp4_demux *m, uint64_t trigger_span)
{
	if (m->cache_window_end <= m->cache_window_start ||
	    m->cache_window_end - m->cache_window_start < trigger_span ||
	    m->cache_window_end <= MP4_CACHE_KEEP_BYTES)
		return;
	uint64_t cutoff = (m->cache_window_end - MP4_CACHE_KEEP_BYTES) &
			  ~(MP4_CACHE_ALIGN_BYTES - 1);
	if (cutoff <= m->cache_window_start)
		return;
	mp4_drop_cache_range(m->fd, m->cache_window_start, cutoff);
	m->cache_window_start = cutoff;
}

static void mp4_track_sample_cache(struct mp4_demux *m,
				   const struct mp4_sample *s)
{
	if (!m->evict_cache || sample_guard || !s->size ||
	    s->offset > (uint64_t)PTRDIFF_MAX ||
	    (uint64_t)PTRDIFF_MAX - s->offset < s->size)
		return;

	uint64_t sample_start = s->offset & ~(MP4_CACHE_ALIGN_BYTES - 1);
	uint64_t sample_end = s->offset + s->size;

	if (!m->cache_window_end) {
		m->cache_window_start = sample_start;
		m->cache_window_end = sample_end;
	} else if (s->offset >= m->cache_window_start &&
		   (s->offset <= m->cache_window_end ||
		    s->offset - m->cache_window_end <= MP4_CACHE_MAX_GAP)) {
		if (sample_end > m->cache_window_end)
			m->cache_window_end = sample_end;
	} else {
		mp4_evict_behind(m, MP4_CACHE_KEEP_BYTES);
		m->cache_window_start = sample_start;
		m->cache_window_end = sample_end;
	}
	mp4_evict_behind(m, MP4_CACHE_KEEP_BYTES + MP4_CACHE_EVICT_STEP);
}

static uint32_t rd_u16(const uint8_t *p) { return (p[0] << 8) | p[1]; }
static uint32_t rd_u32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
static uint64_t rd_u64(const uint8_t *p)
{
	return ((uint64_t)rd_u32(p) << 32) | rd_u32(p + 4);
}

/* Box iterator over a buffer [data, data+size). */
struct box_iter {
	const uint8_t *p;
	const uint8_t *end;
};

static void box_iter_init(struct box_iter *it, const uint8_t *data, uint64_t size)
{
	it->p = data;
	it->end = data + size;
}

static bool box_next(struct box_iter *it, uint32_t *type,
		     const uint8_t **payload, uint64_t *payload_size)
{
	const uint8_t *p = it->p;
	uint64_t size;
	unsigned int hdr = 8;

	/* it->p 恒 <= it->end (每次前进都经过下面的 size 校验), 故 end-p 非负可用。
	 * 一律拿 size 跟剩余空间做减法比较, 不写 p+size —— size 由文件 32/64 位字段
	 * 决定可达 2^64, p+size 会让指针本身溢出(UB), 且回绕后能骗过 > end 的检查。 */
	uint64_t avail = (uint64_t)(it->end - p);
	if (avail < 8)
		return false;

	size = rd_u32(p);
	*type = rd_u32(p + 4);

	if (size == 1) {
		if (avail < 16)
			return false;
		size = rd_u64(p + 8);
		hdr = 16;
	} else if (size == 0) {
		size = avail;
	}

	if (size < hdr || size > avail)
		return false;

	*payload = p + hdr;
	*payload_size = size - hdr;
	it->p = p + size;
	return true;
}

/* Find first child box of `type` within [data, size). */
static bool find_box(const uint8_t *data, uint64_t size, uint32_t type,
		     const uint8_t **payload, uint64_t *payload_size)
{
	struct box_iter it;
	uint32_t t;

	box_iter_init(&it, data, size);
	while (box_next(&it, &t, payload, payload_size))
		if (t == type)
			return true;
	return false;
}

static bool boxes_complete(const uint8_t *data, uint64_t size)
{
	struct box_iter it;
	const uint8_t *payload;
	uint64_t len;
	uint32_t type;
	box_iter_init(&it, data, size);
	while (it.p != it.end)
		if (!box_next(&it, &type, &payload, &len))
			return false;
	return true;
}

struct mdat_extent {
	uint64_t start, end;
};

struct media_layout {
	struct mdat_extent *ranges;
	size_t count;
	size_t budget;
};

static size_t track_budget(void)
{
	size_t budget = MP4_TRACK_BUDGET;
#ifdef __linux__
	/* R0.5 用 IOMMU，解封装的堆、UI 和稍后的解码 DMA 共用普通页。 */
	FILE *file = fopen("/proc/meminfo", "r");
	if (file) {
		char line[128];
		unsigned long long kb;
		while (fgets(line, sizeof(line), file)) {
			if (sscanf(line, "MemAvailable: %llu kB", &kb) == 1) {
				const unsigned reserve_kb = 4096;
				if (kb < reserve_kb + (budget + 1023) / 1024)
					budget = kb > reserve_kb ? (kb - reserve_kb) * 1024 : 0;
				break;
			}
		}
		fclose(file);
	}
#endif
	return budget;
}

static int read_layout(const struct mp4_demux *m, struct media_layout *layout,
		       const uint8_t **moov, uint64_t *moov_sz)
{
	struct box_iter it;
	const uint8_t *p;
	uint64_t size;
	uint32_t type;
	box_iter_init(&it, m->map, m->map_size);
	while (it.p != it.end) {
		if (!box_next(&it, &type, &p, &size))
			return MP4_ERR_FORMAT;
		if (type == FOURCC('m','o','o','v')) {
			if (*moov || !boxes_complete(p, size))
				return MP4_ERR_FORMAT;
			*moov = p;
			*moov_sz = size;
		} else if (type == FOURCC('m','d','a','t')) {
			layout->count++;
		}
	}
	if (!*moov || !layout->count)
		return MP4_ERR_FORMAT;
	if (layout->count > layout->budget / sizeof(*layout->ranges))
		return MP4_ERR_LIMIT;
	layout->ranges = calloc(layout->count, sizeof(*layout->ranges));
	if (!layout->ranges)
		return MP4_ERR_LIMIT;
	size_t i = 0;
	box_iter_init(&it, m->map, m->map_size);
	while (box_next(&it, &type, &p, &size)) {
		if (type == FOURCC('m','d','a','t')) {
			if (i >= layout->count)
				return MP4_ERR_FORMAT;
			layout->ranges[i].start = (uint64_t)(p - m->map);
			layout->ranges[i++].end = (uint64_t)(it.p - m->map);
		}
	}
	return i == layout->count && it.p == it.end ? MP4_OK : MP4_ERR_FORMAT;
}

static uint64_t mdat_end(const struct media_layout *layout, uint64_t off)
{
	size_t lo = 0, hi = layout->count;
	while (lo < hi) {
		size_t mid = lo + (hi - lo) / 2;
		const struct mdat_extent *r = &layout->ranges[mid];
		if (off < r->start)
			hi = mid;
		else if (off >= r->end)
			lo = mid + 1;
		else
			return r->end;
	}
	return 0;
}

static int descriptor(const uint8_t **p, const uint8_t *end,
		      unsigned int tag, const uint8_t **body, size_t *size)
{
	unsigned int n = 0, b, i;
	if (*p == end || *(*p)++ != tag)
		return -1;
	for (i = 0; i < 4; i++) {
		if (*p == end)
			return -1;
		b = *(*p)++;
		n = (n << 7) | (b & 127);
		if (!(b & 128)) {
			if (n > (size_t)(end - *p))
				return -1;
			*body = *p;
			*size = n;
			*p += n;
			return 0;
		}
	}
	return -1;
}

static unsigned int asc_bits(const uint8_t *buf, size_t len,
			     unsigned int *bit, unsigned int count)
{
	unsigned int v = 0;
	if (*bit + count > len * 8)
		return UINT_MAX;
	while (count--) {
		unsigned int pos = (*bit)++;
		v = (v << 1) | ((buf[pos >> 3] >> (7 - (pos & 7))) & 1);
	}
	return v;
}

static int parse_audio_stsd(struct mp4_demux *m, const uint8_t *data,
			    uint64_t size)
{
	static const unsigned int rates[] = {96000, 88200, 64000, 48000,
		44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350};
	const uint8_t *entry, *esds, *p, *body, *end;
	uint64_t esds_size;
	size_t n;
	unsigned int flags, aot, rate, channels, bit = 0;
	uint32_t entry_size;
	if (size < 44 || rd_u32(data + 4) != 1)
		return -1;
	entry = data + 8;
	entry_size = rd_u32(entry);
	if (entry_size < 36 || entry_size > size - 8 ||
	    rd_u32(entry + 4) != FOURCC('m', 'p', '4', 'a') ||
	    rd_u16(entry + 16) != 0)
		return -1;
	if (!find_box(entry + 36, entry_size - 36, FOURCC('e','s','d','s'),
		      &esds, &esds_size) || esds_size < 4)
		return -1;
	p = esds + 4;
	if (descriptor(&p, esds + esds_size, 3, &body, &n) || n < 3)
		return -1;
	p = body + 3;
	end = body + n;
	flags = body[2];
	if (flags & 128) {
		if (end - p < 2) return -1;
		p += 2;
	}
	if (flags & 64) {
		if (p == end || (size_t)(end - p - 1) < *p) return -1;
		p += 1 + *p;
	}
	if (flags & 32) {
		if (end - p < 2) return -1;
		p += 2;
	}
	if (descriptor(&p, end, 4, &body, &n) || n < 13 ||
	    body[0] != 0x40 || (body[1] >> 2) != 5)
		return -1;
	p = body + 13;
	if (descriptor(&p, body + n, 5, &body, &n) || n < 2 ||
	    n > MP4_MAX_EXTRADATA)
		return -1;
	aot = asc_bits(body, n, &bit, 5);
	rate = asc_bits(body, n, &bit, 4);
	channels = asc_bits(body, n, &bit, 4);
	if (rate >= sizeof(rates) / sizeof(rates[0]) || channels < 1 ||
	    channels > 2)
		return -1;
	if (aot == 5 || aot == 29) {
		/* HE-AAC v1 (SBR) / v2 (SBR+PS) wrapping 1024-sample AAC-LC. */
		unsigned int ext_rate = asc_bits(body, n, &bit, 4);
		unsigned int base_aot = asc_bits(body, n, &bit, 5);
		if (ext_rate >= sizeof(rates) / sizeof(rates[0]) ||
		    base_aot != 2 || asc_bits(body, n, &bit, 3) != 0)
			return -1;
		rate = ext_rate;
		if (aot == 29)
			channels = 2;
	} else if (aot != 2 || asc_bits(body, n, &bit, 3) != 0) {
		return -1;
	}
	m->codec = MP4_CODEC_AAC;
	m->sample_rate = rates[rate];
	m->channels = channels;
	m->extradata = (uint8_t *)body;
	m->extradata_size = n;
	return 0;
}

/* Parse stsd to detect codec, extradata, and NAL length size. */
static int parse_stsd(struct mp4_demux *m, const uint8_t *data, uint64_t size)
{
	const uint8_t *entry, *cfg;
	uint64_t cfg_size;
	uint32_t fmt;
	uint32_t entry_count;

	if (size < 16)
		return -1;
	entry_count = rd_u32(data + 4);
	if (entry_count != 1)
		return -1;

	/* First sample entry box starts at offset 8. */
	entry = data + 8;
	if (entry + 8 > data + size)
		return -1;

	fmt = rd_u32(entry + 4);
	switch (fmt) {
	case FOURCC('a', 'v', 'c', '1'):
	case FOURCC('a', 'v', 'c', '3'):
		m->codec = MP4_CODEC_H264;
		break;
	case FOURCC('h', 'v', 'c', '1'):
	case FOURCC('h', 'e', 'v', '1'):
		m->codec = MP4_CODEC_H265;
		break;
	default:
		fprintf(stderr, "mp4: unsupported sample format '%.4s'\n",
			(const char *)(entry + 4));
		return -1;
	}

	/* VisualSampleEntry: width/height at offset 8(base)+16 / +18 within
	 * entry content (after the 8-byte box header). */
	if (size - 8 >= 36) {
		m->width = rd_u16(entry + 8 + 24);
		m->height = rd_u16(entry + 8 + 26);
	}

	/* Child config box (avcC/hvcC) starts after base(8)+visual(70)=78. */
	{
		uint64_t entry_size = rd_u32(entry);
		const uint8_t *children;
		uint64_t children_size;

		if (entry_size < 8 + 78 || entry_size > size - 8)
			return -1;
		children = entry + 8 + 78;
		children_size = entry_size - (8 + 78);
		if (!boxes_complete(children, children_size))
			return -1;

		uint32_t cfg_type = (m->codec == MP4_CODEC_H264) ?
			FOURCC('a', 'v', 'c', 'C') : FOURCC('h', 'v', 'c', 'C');
		if (!find_box(children, children_size, cfg_type, &cfg, &cfg_size)) {
			fprintf(stderr, "mp4: missing decoder config box\n");
			return -1;
		}
	}

	/* transient pointer into the read-only map; mp4_open() replaces it with
	 * an owned malloc'd copy before dropping the mapping */
	if (cfg_size > MP4_MAX_EXTRADATA)
		return -1;
	m->extradata = (uint8_t *)cfg;
	m->extradata_size = (unsigned int)cfg_size;

	if (m->codec == MP4_CODEC_H264) {
		if (cfg_size < 5)
			return -1;
		m->nal_length_size = (cfg[4] & 0x3) + 1;
	} else {
		if (cfg_size < 23)
			return -1;
		m->nal_length_size = (cfg[21] & 0x3) + 1;
	}

	return cfg[0] == 1 && m->nal_length_size != 3 ? 0 : -1;
}

/* Build the sample list from stsz/stsc/stco(co64). */
static int build_samples(struct mp4_demux *m, const uint8_t *stbl,
			 uint64_t stbl_size, const struct media_layout *layout)
{
	const uint8_t *stsz, *stsc, *stco, *co64, *stss;
	uint64_t stsz_sz, stsc_sz, stco_sz, co64_sz, stss_sz;
	uint32_t sample_count, sample_size_default;
	uint32_t chunk_count;
	bool is_co64 = false;
	unsigned int i, s;

	if (!find_box(stbl, stbl_size, FOURCC('s', 't', 's', 'z'), &stsz, &stsz_sz)) {
		fprintf(stderr, "mp4: missing stsz\n");
		return -1;
	}
	if (!find_box(stbl, stbl_size, FOURCC('s', 't', 's', 'c'), &stsc, &stsc_sz)) {
		fprintf(stderr, "mp4: missing stsc\n");
		return -1;
	}
	if (find_box(stbl, stbl_size, FOURCC('s', 't', 'c', 'o'), &stco, &stco_sz)) {
		is_co64 = false;
	} else if (find_box(stbl, stbl_size, FOURCC('c', 'o', '6', '4'), &co64,
			    &co64_sz)) {
		is_co64 = true;
		stco = co64;
		stco_sz = co64_sz;
	} else {
		fprintf(stderr, "mp4: missing stco/co64\n");
		return -1;
	}

	if (stsz_sz < 12)
		return -1;
	sample_size_default = rd_u32(stsz + 4);
	sample_count = rd_u32(stsz + 8);
	if (sample_count == 0)
		return -1;
	/* sample_count 是 32 位可控字段, 不设上限 calloc 会请求上 GB 内存 ——
	 * 64MB 设备直接 OOM。用文件实际尺寸/表长度封顶: 变长模式下每个 sample 在
	 * stsz 表里占 4 字节, 定长模式下总数据量不能超过整个文件, 都不可能超过
	 * 文件字节数, 畸形的巨大计数据此被挡在 calloc 之前。 */
	if (sample_size_default == 0) {
		if ((uint64_t)sample_count > (stsz_sz - 12) / 4)
			return -1;
	} else if ((uint64_t)sample_count * sample_size_default > m->map_size) {
		return -1;
	}

	chunk_count = (stco_sz >= 8) ? rd_u32(stco + 4) : 0;
	if (chunk_count == 0 || chunk_count > sample_count)
		return -1;
	/* chunk_count 同为可控 32 位字段。build_samples 的 stsc 遍历会跑满
	 * chunk_count 次(spc==0 的块 sample_idx 不前进), 不封顶就是 40 亿次死循环。
	 * 每块偏移在 stco/co64 表里占 4/8 字节, 条目数不可能超过表长。 */
	if (chunk_count > (stco_sz - 8) / (is_co64 ? 8 : 4))
		return -1;

	/* 时间戳排序可能另需一份指针数组。采样缓冲在排序结束后才分配。 */
	uint64_t index_bytes = (uint64_t)sample_count * sizeof(*m->samples);
	uint64_t directory_bytes = layout->count * sizeof(*layout->ranges);
	uint64_t sort_bytes = (uint64_t)sample_count * 2 * sizeof(m->samples);
	if (directory_bytes + index_bytes + sort_bytes > layout->budget)
		return MP4_ERR_LIMIT;
	m->samples = calloc(sample_count, sizeof(*m->samples));
	if (!m->samples)
		return MP4_ERR_LIMIT;
	m->samples_count = sample_count;

	/* Per-sample sizes. */
	for (s = 0; s < sample_count; s++) {
		if (sample_size_default != 0) {
			m->samples[s].size = sample_size_default;
		} else {
			const uint8_t *e = stsz + 12 + (uint64_t)s * 4;
			if (e + 4 > stsz + stsz_sz)
				goto fail;
			m->samples[s].size = rd_u32(e);
		}
		m->samples[s].sync = true; /* default: all sync unless stss */
		if (!m->samples[s].size)
			goto fail;
		if (m->samples[s].size > m->max_sample_size)
			m->max_sample_size = m->samples[s].size;
	}
	if (m->max_sample_size > MP4_MAX_SAMPLE_SIZE ||
	    index_bytes + directory_bytes + m->max_sample_size +
	    m->extradata_size > layout->budget)
		return MP4_ERR_LIMIT;

	/* Walk stsc to know samples-per-chunk, then assign offsets. */
	{
		uint32_t stsc_entries = (stsc_sz >= 8) ? rd_u32(stsc + 4) : 0;
		const uint8_t *e;
		uint32_t sample_idx = 0;
		uint32_t ci;
		uint32_t active = 0;

		if (stsc_entries == 0 || stsc_entries > (stsc_sz - 8) / 12)
			goto fail;
		e = stsc + 8;
		for (i = 0; i < stsc_entries; i++) {
			const uint8_t *v = e + (uint64_t)i * 12;
			if ((!i && rd_u32(v) != 1) || rd_u32(v) > chunk_count ||
			    (i && rd_u32(v) <= rd_u32(v - 12)) ||
			    !rd_u32(v + 4) || rd_u32(v + 8) != 1)
				goto fail;
		}

		for (ci = 0; ci < chunk_count; ci++) {
			uint32_t chunk_no = ci + 1; /* 1-based */
			uint32_t spc = 0;
			uint32_t k;
			uint64_t off;

			/* find samples-per-chunk for this chunk: last entry whose
			 * first_chunk <= chunk_no */
			while (active + 1 < stsc_entries &&
			       rd_u32(e + (uint64_t)(active + 1) * 12) <= chunk_no)
				active++;
			spc = rd_u32(e + (uint64_t)active * 12 + 4);
			if (spc > sample_count - sample_idx)
				goto fail;

			/* chunk offset */
			if (is_co64)
				off = rd_u64(stco + 8 + (uint64_t)ci * 8);
			else
				off = rd_u32(stco + 8 + (uint64_t)ci * 4);

			uint64_t end = mdat_end(layout, off);
			for (k = 0; k < spc; k++) {
				if (off >= end || m->samples[sample_idx].size > end - off)
					goto fail;
				m->samples[sample_idx].offset = off;
				off += m->samples[sample_idx].size;
				sample_idx++;
			}
		}
		if (sample_idx < sample_count) {
			fprintf(stderr,
				"mp4: only mapped %u/%u samples\n",
				sample_idx, sample_count);
			goto fail;
		}
	}

	/* Sync samples (stss). If present, only listed samples are sync. */
	if (find_box(stbl, stbl_size, FOURCC('s', 't', 's', 's'), &stss, &stss_sz)) {
		uint32_t n = (stss_sz >= 8) ? rd_u32(stss + 4) : 0;
		if (stss_sz < 8 || n > (stss_sz - 8) / 4)
			goto fail;
		for (s = 0; s < m->samples_count; s++)
			m->samples[s].sync = false;
		for (i = 0; i < n; i++) {
			const uint8_t *e = stss + 8 + (uint64_t)i * 4;
			uint32_t idx;
			if (e + 4 > stss + stss_sz)
				break;
			idx = rd_u32(e);
			if (idx < 1 || idx > m->samples_count || (i && idx <= rd_u32(e - 4)))
				goto fail;
			m->samples[idx - 1].sync = true;
		}
	}

	return 0;

fail:
	free(m->samples);
	m->samples = NULL;
	m->samples_count = 0;
	return -1;
}

static int64_t to_us(int64_t ticks, uint32_t scale)
{
	int64_t value = ticks * 1000000;
	return value / scale + (value % scale >= (int64_t)(scale + 1ULL) / 2) -
		(- (value % scale) >= (int64_t)(scale + 1ULL) / 2);
}

static int compare_pts(const void *left, const void *right)
{
	const struct mp4_sample *a = *(struct mp4_sample *const *)left;
	const struct mp4_sample *b = *(struct mp4_sample *const *)right;
	return (a->pts_us > b->pts_us) - (a->pts_us < b->pts_us);
}

unsigned int mp4_startup_ordered_prefix(const struct mp4_demux *m)
{
	if (!m || !m->samples_count || !m->samples || !m->samples[0].sync ||
	    m->samples[0].pts_us != m->presentation_start_us)
		return 0;

	unsigned int prefix = m->samples_count;
	int64_t earliest_later = m->samples[prefix - 1].pts_us;
	/* A distant B frame or duplicate PTS can invalidate an earlier sample
	 * even when its immediate successor has a larger timestamp. */
	for (unsigned int i = m->samples_count; i-- > 0;) {
		const struct mp4_sample *sample = &m->samples[i];
		if (!sample->presentation_duration_us || (i && sample->sync) ||
		    (i < m->samples_count - 1 && sample->pts_us >= earliest_later))
			prefix = i;
		if (sample->pts_us < earliest_later)
			earliest_later = sample->pts_us;
	}
	return prefix;
}

static int build_presentation_timing(struct mp4_demux *m, int64_t start_us)
{
	struct mp4_sample **order;
	unsigned int i, next;
	if (!m->samples_count || sizeof(*order) > SIZE_MAX / m->samples_count)
		return -1;
	order = malloc((size_t)m->samples_count * sizeof(*order));
	if (!order)
		return -1;
	for (i = 0; i < m->samples_count; i++)
		order[i] = &m->samples[i];
	qsort(order, m->samples_count, sizeof(*order), compare_pts);
	for (i = 0; i < m->samples_count; i = next) {
		int64_t pts = order[i]->pts_us;
		int64_t end;
		next = i + 1;
		while (next < m->samples_count && order[next]->pts_us == pts)
			next++;
		end = next < m->samples_count ? order[next]->pts_us : m->duration_us;
		if (end > m->duration_us)
			end = m->duration_us;
		int64_t duration = 0;
		if (end > start_us && end > pts) {
			if (pts < 0 && end > INT64_MAX + pts) {
				free(order);
				return -1;
			}
			duration = end - pts;
		}
		for (unsigned int j = i; j < next; j++)
			order[j]->presentation_duration_us = duration;
	}
	free(order);
	return 0;
}

static int build_timing(struct mp4_demux *m, const uint8_t *stbl,
			uint64_t stbl_size, const uint8_t *trak, uint64_t trak_size,
			uint32_t scale, uint32_t movie_scale)
{
	const uint8_t *table, *edts, *elst;
	uint64_t size, edts_size, elst_size;
	uint32_t n, i, j, index = 0;
	int64_t ticks = 0, shift = 0, media_start = 0, edited_end = -1;
	if (!scale || !find_box(stbl, stbl_size, FOURCC('s','t','t','s'), &table, &size) ||
	    size < 8 || table[0] != 0 || (n = rd_u32(table + 4)) > (size - 8) / 8)
		return -1;
	for (i = 0; i < n; i++) {
		uint32_t count = rd_u32(table + 8 + (uint64_t)i * 8);
		uint32_t delta = rd_u32(table + 12 + (uint64_t)i * 8);
		if (!count || count > m->samples_count - index || !delta)
			return -1;
		if (!i) m->stts_delta = delta;
		for (j = 0; j < count; j++, index++) {
			struct mp4_sample *s = &m->samples[index];
			if (ticks > INT64_MAX / 1000000 - delta)
				return -1;
			s->dts_us = s->pts_us = ticks;
			ticks += delta;
			s->duration_us = delta;
		}
	}
	if (index != m->samples_count)
		return -1;
	int64_t nominal = to_us(m->stts_delta, scale);
	m->frame_duration_us = nominal <= UINT32_MAX ? (uint32_t)nominal : 0;
	if (find_box(stbl, stbl_size, FOURCC('c','t','t','s'), &table, &size)) {
		if (size < 8 || table[0] > 1 || (n = rd_u32(table + 4)) > (size - 8) / 8)
			return -1;
		index = 0;
		for (i = 0; i < n; i++) {
			uint32_t count = rd_u32(table + 8 + (uint64_t)i * 8);
			uint32_t raw = rd_u32(table + 12 + (uint64_t)i * 8);
			int64_t offset = table[0] ? (int64_t)(int32_t)raw : (int64_t)raw;
			if (!count || count > m->samples_count - index)
				return -1;
			for (j = 0; j < count; j++, index++) {
				if (m->samples[index].dts_us + offset > INT64_MAX / 1000000)
					return -1;
				m->samples[index].pts_us = m->samples[index].dts_us + offset;
			}
		}
		if (index != m->samples_count)
			return -1;
	}
	bool has_edits = find_box(trak, trak_size, FOURCC('e','d','t','s'), &edts, &edts_size);
	if (has_edits && !boxes_complete(edts, edts_size))
		return -1;
	if (has_edits && find_box(edts, edts_size, FOURCC('e','l','s','t'), &elst, &elst_size)) {
		if (!movie_scale || elst_size < 8 || elst[0] > 1)
			return -1;
		n = rd_u32(elst + 4);
		unsigned int stride = elst[0] ? 20 : 12;
		if (!n || n > 2 || n > (elst_size - 8) / stride)
			goto unsupported_edit;
		for (i = 0; i < n; i++) {
			const uint8_t *e = elst + 8 + i * stride;
			uint64_t duration = elst[0] ? rd_u64(e) : rd_u32(e);
			int64_t media = elst[0] ? (int64_t)rd_u64(e + 8) : (int32_t)rd_u32(e + 4);
			if (rd_u32(e + stride - 4) != 0x10000 ||
			    duration > INT64_MAX / 1000000 || media < -1 ||
			    media > INT64_MAX / 1000000)
				goto unsupported_edit;
			if (media == -1) {
				if (i || n != 2) goto unsupported_edit;
				shift = to_us(duration, movie_scale);
			} else {
				if (i + 1 != n) goto unsupported_edit;
				if (shift > INT64_MAX - to_us(duration, movie_scale)) return -1;
				edited_end = shift + to_us(duration, movie_scale);
				media_start = media;
			}
		}
	}
	for (i = 0; i < m->samples_count; i++) {
		struct mp4_sample *s = &m->samples[i];
		if (s->pts_us - media_start < -INT64_MAX / 1000000 ||
		    s->pts_us - media_start > INT64_MAX / 1000000 - s->duration_us)
			return -1;
		s->duration_us = to_us(s->duration_us, scale);
		s->pts_us = to_us(s->pts_us - media_start, scale);
		s->dts_us = to_us(s->dts_us - media_start, scale);
		if (shift > 0 && (s->pts_us > INT64_MAX - shift - s->duration_us ||
				 s->dts_us > INT64_MAX - shift)) return -1;
		s->pts_us += shift;
		s->dts_us += shift;
		if (s->pts_us + s->duration_us > m->duration_us)
			m->duration_us = s->pts_us + s->duration_us;
	}
	if (edited_end >= 0) m->duration_us = edited_end;
	m->presentation_start_us = shift;
	return build_presentation_timing(m, shift);
unsupported_edit:
	fprintf(stderr, "mp4: unsupported edit list (requires one rate-1 edit with optional leading empty edit)\n");
	return -1;
}

static int parse_trak(struct mp4_demux *m, const uint8_t *trak, uint64_t size,
		      bool audio, uint32_t movie_scale, const struct media_layout *layout)
{
	const uint8_t *mdia, *hdlr, *minf, *stbl, *stsd, *tkhd;
	uint64_t mdia_sz, hdlr_sz, minf_sz, stbl_sz, stsd_sz, tkhd_sz;

	if (!boxes_complete(trak, size))
		return MP4_ERR_FORMAT;
	if (!find_box(trak, size, FOURCC('m', 'd', 'i', 'a'), &mdia, &mdia_sz))
		return MP4_ERR_NO_TRACK;
	if (!boxes_complete(mdia, mdia_sz))
		return MP4_ERR_FORMAT;
	if (!find_box(mdia, mdia_sz, FOURCC('h', 'd', 'l', 'r'), &hdlr, &hdlr_sz))
		return MP4_ERR_NO_TRACK;
	/* hdlr: version/flags(4) pre_defined(4) handler_type(4) */
	if (hdlr_sz < 12 || rd_u32(hdlr + 8) !=
	    (audio ? FOURCC('s','o','u','n') : FOURCC('v','i','d','e')))
		return MP4_ERR_NO_TRACK;

	if (!find_box(mdia, mdia_sz, FOURCC('m', 'i', 'n', 'f'), &minf, &minf_sz))
		return MP4_ERR_FORMAT;
	if (!boxes_complete(minf, minf_sz) ||
	    !find_box(minf, minf_sz, FOURCC('s', 't', 'b', 'l'), &stbl, &stbl_sz) ||
	    !boxes_complete(stbl, stbl_sz))
		return MP4_ERR_FORMAT;
	if (!find_box(stbl, stbl_sz, FOURCC('s', 't', 's', 'd'), &stsd, &stsd_sz))
		return MP4_ERR_FORMAT;

	if ((audio ? parse_audio_stsd(m, stsd, stsd_sz) : parse_stsd(m, stsd, stsd_sz)) < 0)
		return MP4_ERR_FORMAT;

	/* tkhd dimensions (16.16 fixed) override SampleEntry if present. */
	if (find_box(trak, size, FOURCC('t', 'k', 'h', 'd'), &tkhd, &tkhd_sz) &&
	    tkhd_sz >= 8) {
		unsigned int w = rd_u32(tkhd + tkhd_sz - 8) >> 16;
		unsigned int h = rd_u32(tkhd + tkhd_sz - 4) >> 16;
		if (w && h) {
			m->width = w;
			m->height = h;
		}
	}

	int rc = build_samples(m, stbl, stbl_sz, layout);
	if (rc < 0)
		return rc == MP4_ERR_LIMIT ? rc : MP4_ERR_FORMAT;

	/* mdhd: timescale at +12 (version 0) / +20 (version 1) */
	{
		const uint8_t *mdhd;
		uint64_t mdhd_sz;
		uint32_t timescale = 0;

		if (find_box(mdia, mdia_sz, FOURCC('m', 'd', 'h', 'd'), &mdhd,
			     &mdhd_sz) && mdhd_sz >= 4 && mdhd[0] <= 1 &&
		    mdhd_sz >= (mdhd[0] == 1 ? 24u : 16u))
			timescale = rd_u32(mdhd + (mdhd[0] == 1 ? 20 : 12));

		if (build_timing(m, stbl, stbl_sz, trak, size, timescale, movie_scale))
			return MP4_ERR_FORMAT;
	}

	return MP4_OK;
}

static int open_track(struct mp4_demux *m, const char *path, bool audio)
{
	struct stat st;
	const uint8_t *moov = NULL;
	uint64_t moov_sz = 0;
	struct media_layout layout = {0};
	struct box_iter it;
	uint32_t type;
	const uint8_t *payload;
	uint64_t payload_sz;
	bool found = false;
	int result = MP4_ERR_FORMAT;
	uint32_t movie_scale = 0;

	memset(m, 0, sizeof(*m));
	m->fd = -1;

	m->fd = open(path, O_RDONLY);
	if (m->fd < 0) {
		fprintf(stderr, "mp4: cannot open %s\n", path);
		return -1;
	}
	if (fstat(m->fd, &st) < 0 || st.st_size <= 0 ||
	    (uint64_t)st.st_size > PTRDIFF_MAX)
		goto fail;

	m->map_size = (uint64_t)st.st_size;
	m->map = mmap(NULL, m->map_size, PROT_READ, MAP_PRIVATE, m->fd, 0);
	if (m->map == MAP_FAILED) {
		m->map = NULL;
		fprintf(stderr, "mp4: mmap failed\n");
		goto fail;
	}

	layout.budget = track_budget();
	result = read_layout(m, &layout, &moov, &moov_sz);
	if (result < 0)
		goto fail;

	/* Iterate trak boxes, pick the video one. */
	if (find_box(moov, moov_sz, FOURCC('m','v','h','d'), &payload, &payload_sz) &&
	    payload_sz >= 4 && payload[0] <= 1 &&
	    payload_sz >= (payload[0] ? 24u : 16u))
		movie_scale = rd_u32(payload + (payload[0] ? 20 : 12));
	box_iter_init(&it, moov, moov_sz);
	result = MP4_ERR_NO_TRACK;
	while (box_next(&it, &type, &payload, &payload_sz)) {
		if (type != FOURCC('t', 'r', 'a', 'k'))
			continue;
		result = parse_trak(m, payload, payload_sz, audio, movie_scale, &layout);
		if (result == MP4_OK) {
			found = true;
			break;
		}
		if (result != MP4_ERR_NO_TRACK)
			break;
	}

	if (!found) {
		fprintf(stderr, "mp4: %s %s track\n", result == MP4_ERR_LIMIT ? "working set too large for" :
			result == MP4_ERR_NO_TRACK ? "no" : "unsupported or malformed",
			audio ? "AAC-LC audio" : "video");
		goto fail;
	}
	result = MP4_ERR_FORMAT;

	/*
	 * Header parsed. Lift extradata out of the map into an owned copy and
	 * allocate the reusable sample buffer, then drop the mapping — playback
	 * reads samples with pread() so a removed card can't SIGBUS us.
	 * (m->extradata still points into the map here; on any goto fail before
	 * this, mp4_close munmaps and must NOT free it — hence the map!=NULL
	 * guard there.)
	 */
	if (m->max_sample_size > MP4_MAX_SAMPLE_SIZE ||
	    m->extradata_size > MP4_MAX_EXTRADATA) {
		fprintf(stderr, "mp4: implausible sizes (sample=%u extradata=%u)\n",
			m->max_sample_size, m->extradata_size);
		goto fail;
	}

	if (m->extradata_size) {
		uint8_t *ed = malloc(m->extradata_size);
		if (!ed)
			goto fail;
		memcpy(ed, m->extradata, m->extradata_size);
		m->extradata = ed;		/* owned now */
	} else {
		m->extradata = NULL;
	}
	m->sample_buf_cap = m->max_sample_size;
	m->sample_buf = malloc(m->sample_buf_cap ? m->sample_buf_cap : 1);
	if (!m->sample_buf) {
		free(m->extradata);		/* owned copy; avoid leak */
		m->extradata = NULL;
		goto fail;
	}

	munmap((void *)m->map, m->map_size);
	free(layout.ranges);
	m->evict_cache = m->map_size > MP4_CACHE_EVICT_MIN_FILE;
	m->map = NULL;
	m->map_size = 0;
	return 0;

fail:
	free(layout.ranges);
	mp4_close(m);
	return result;
}

int mp4_open(struct mp4_demux *m, const char *path)
{
	return open_track(m, path, false);
}

int mp4_open_audio(struct mp4_demux *m, const char *path)
{
	return open_track(m, path, true);
}

void mp4_close(struct mp4_demux *m)
{
	if (m->evict_cache && !sample_guard)
		mp4_evict_behind(m, MP4_CACHE_KEEP_BYTES);
	if (m->samples)
		free(m->samples);
	if (m->map)
		/* still mapped => extradata points into the map, not owned */
		munmap((void *)m->map, m->map_size);
	else if (m->extradata)
		free(m->extradata);		/* owned copy lifted out of the map */
	if (m->sample_buf)
		free(m->sample_buf);
	if (m->fd >= 0)
		close(m->fd);
	memset(m, 0, sizeof(*m));
	m->fd = -1;
}

void mp4_set_sample_guard(mp4_sample_guard guard)
{
	sample_guard = guard;
}

int mp4_read_sample(struct mp4_demux *m, unsigned int index,
		    const uint8_t **data, uint32_t *size)
{
	const struct mp4_sample *s;
	ssize_t n;

	if (index >= m->samples_count)
		return MP4_ERR_RANGE;
	s = &m->samples[index];
	if (s->size > m->sample_buf_cap)
		return MP4_ERR_RANGE;	/* can't happen: buf == max_sample_size */

	if (sample_guard && sample_guard(m, index))
		return MP4_ERR_IO;
	n = pread(m->fd, m->sample_buf, s->size, (off_t)s->offset);
	if (n < 0 || (uint32_t)n != s->size)
		return MP4_ERR_IO;	/* short read / EIO: card gone, stop */
	mp4_track_sample_cache(m, s);

	if (data)
		*data = m->sample_buf;
	if (size)
		*size = s->size;
	return MP4_OK;
}
