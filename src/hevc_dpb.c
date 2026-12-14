/*
 * H.265 DPB：RPS 分组 (8.3.2)、参考列表构造 (8.3.4)、显示重排 (C.5.2)。
 */

#include <string.h>

#include "hevc_dpb.h"

void hevc_dpb_init(struct hevc_dpb *d, int capacity,
		   int max_dec_pic_buffering, int reorder_depth)
{
	int i;

	memset(d, 0, sizeof(*d));
	if (capacity > HEVC_DPB_MAX_SLOTS)
		capacity = HEVC_DPB_MAX_SLOTS;
	d->capacity = capacity;
	d->max_dec_pic_buffering = max_dec_pic_buffering;
	d->reorder_depth = reorder_depth;
	d->cur = -1;
	d->ts_counter = 1;	/* 0 留给"无参考"，避免和空表项撞 */

	for (i = 0; i < HEVC_DPB_MAX_SLOTS; i++)
		d->pics[i].slot = i;
}

void hevc_dpb_reset(struct hevc_dpb *d, uint32_t keep_on_screen)
{
	int capacity = d->capacity;
	int max_dec_pic_buffering = d->max_dec_pic_buffering;
	int reorder_depth = d->reorder_depth;
	uint64_t ts_counter = d->ts_counter;
	int i;

	hevc_dpb_init(d, capacity, max_dec_pic_buffering, reorder_depth);
	d->ts_counter = ts_counter;

	for (i = 0; i < d->capacity; i++) {
		if (!(keep_on_screen & (1u << (unsigned int)i)))
			continue;
		d->pics[i].used = true;
		d->pics[i].on_screen = true;
	}
}

/* 槽位可回收的条件：不是参考、已显示、且已离屏 */
static void reclaim(struct hevc_dpb_pic *p)
{
	if (p->used && !p->is_ref && !p->needed_for_output && !p->on_screen)
		p->used = false;
}

static struct hevc_dpb_pic *find_by_poc(struct hevc_dpb *d, int32_t poc,
					bool long_term_match, int32_t lsb_mask)
{
	int i;

	for (i = 0; i < d->capacity; i++) {
		struct hevc_dpb_pic *p = &d->pics[i];

		if (!p->used || !p->is_ref || i == d->cur)
			continue;
		if (long_term_match) {
			/* 长期参考在 msb 缺席时只按 POC 低位匹配 (8.3.2) */
			if (lsb_mask) {
				if ((p->poc & lsb_mask) == (poc & lsb_mask))
					return p;
			} else if (p->poc == poc) {
				return p;
			}
		} else if (p->poc == poc) {
			return p;
		}
	}
	return NULL;
}

/* 把一张参考图登记进交给控制集的 dpb 表，返回它的下标 */
static int add_entry(struct hevc_dpb *d, const struct hevc_dpb_pic *p)
{
	int i;

	for (i = 0; i < d->n_entries; i++)
		if (d->entries[i].ts == p->ts)
			return i;	/* 已在表里 */

	if (d->n_entries >= HEVC_DPB_MAX_ENTRIES)
		return -1;
	d->entries[d->n_entries].ts = p->ts;
	d->entries[d->n_entries].poc = p->poc;
	d->entries[d->n_entries].long_term = p->long_term;
	return d->n_entries++;
}

/*
 * 8.3.4 参考列表构造。临时表按 (Before, After, LtCurr) 循环填满到
 * NumRpsCurrTempList，再按 list_entry 重排(或直接截断)。L1 把 Before/After
 * 的顺序对调。
 */
static void build_ref_list(struct hevc_dpb *d, const struct hevc_slice_hdr *h,
			   int which)
{
	const struct hevc_ref_sets *s = &d->sets;
	const uint8_t *first = which == 0 ? s->st_before : s->st_after;
	uint8_t n_first = which == 0 ? s->n_st_before : s->n_st_after;
	const uint8_t *second = which == 0 ? s->st_after : s->st_before;
	uint8_t n_second = which == 0 ? s->n_st_after : s->n_st_before;
	uint8_t tmp[HEVC_DPB_MAX_ENTRIES * 3];
	unsigned int n_total = (unsigned int)n_first + n_second + s->n_lt;
	unsigned int n_active = (which == 0 ? h->num_ref_idx_l0_active_minus1
					    : h->num_ref_idx_l1_active_minus1) + 1u;
	unsigned int n_temp = n_active > n_total ? n_active : n_total;
	unsigned int r = 0, i;
	uint8_t *out = which == 0 ? d->ref_list0 : d->ref_list1;
	uint8_t *n_out = which == 0 ? &d->n_ref_list0 : &d->n_ref_list1;
	const uint8_t *entry = which == 0 ? h->rplm.list_entry_l0
					  : h->rplm.list_entry_l1;
	bool modif = which == 0 ? h->rplm.ref_pic_list_modification_flag_l0
				: h->rplm.ref_pic_list_modification_flag_l1;

	*n_out = 0;
	if (n_total == 0)
		return;
	if (n_temp > sizeof(tmp))
		n_temp = sizeof(tmp);

	while (r < n_temp) {
		for (i = 0; i < n_first && r < n_temp; i++)
			tmp[r++] = first[i];
		for (i = 0; i < n_second && r < n_temp; i++)
			tmp[r++] = second[i];
		for (i = 0; i < s->n_lt && r < n_temp; i++)
			tmp[r++] = s->lt[i];
	}

	if (n_active > HEVC_DPB_MAX_ENTRIES)
		n_active = HEVC_DPB_MAX_ENTRIES;
	for (i = 0; i < n_active; i++) {
		unsigned int src = modif ? entry[i] : i;

		if (src >= n_temp)
			src = 0;
		out[i] = tmp[src];
	}
	*n_out = (uint8_t)n_active;
}

int hevc_dpb_begin_frame(struct hevc_dpb *d, const struct hevc_slice_hdr *h,
			 uint64_t *ts_out)
{
	const struct hevc_st_rps *rps = &h->rps;
	int32_t lsb_mask = 0;
	unsigned int i, n_lt;
	int slot = -1;

	d->n_entries = 0;
	memset(&d->sets, 0, sizeof(d->sets));
	d->n_ref_list0 = d->n_ref_list1 = 0;

	/*
	 * IDR 把此前所有参考一笔勾销。非 IDR 则先全部降级，再由下面的 RPS
	 * 逐张"复权" —— H.265 每帧给的是完整集合，不是增量。
	 */
	if (hevc_nal_is_idr(h->nal_unit_type)) {
		for (i = 0; i < (unsigned int)d->capacity; i++) {
			d->pics[i].is_ref = false;
			d->pics[i].long_term = false;
			reclaim(&d->pics[i]);
		}
	} else {
		bool keep[HEVC_DPB_MAX_SLOTS];

		memset(keep, 0, sizeof(keep));

		/* 短期：负向(Before) */
		for (i = 0; i < rps->num_negative_pics; i++) {
			int32_t poc = h->poc + rps->delta_poc_s0[i];
			struct hevc_dpb_pic *p = find_by_poc(d, poc, false, 0);

			if (!p)
				continue;	/* 参考缺失(如从 CRA 起播)，跳过 */
			keep[p->slot] = true;
			p->long_term = false;
			if (rps->used_by_curr_pic_s0[i]) {
				int e = add_entry(d, p);

				if (e >= 0 &&
				    d->sets.n_st_before < HEVC_DPB_MAX_ENTRIES)
					d->sets.st_before[d->sets.n_st_before++] =
						(uint8_t)e;
			}
		}
		/* 短期：正向(After) */
		for (i = 0; i < rps->num_positive_pics; i++) {
			int32_t poc = h->poc + rps->delta_poc_s1[i];
			struct hevc_dpb_pic *p = find_by_poc(d, poc, false, 0);

			if (!p)
				continue;
			keep[p->slot] = true;
			p->long_term = false;
			if (rps->used_by_curr_pic_s1[i]) {
				int e = add_entry(d, p);

				if (e >= 0 &&
				    d->sets.n_st_after < HEVC_DPB_MAX_ENTRIES)
					d->sets.st_after[d->sets.n_st_after++] =
						(uint8_t)e;
			}
		}
		/* 长期 */
		n_lt = (unsigned int)h->num_long_term_sps + h->num_long_term_pics;
		for (i = 0; i < n_lt && i < HEVC_MAX_REFS; i++) {
			struct hevc_dpb_pic *p;

			/* msb 缺席时按 POC 低位匹配 */
			lsb_mask = h->lt_msb_present[i] ? 0 : h->poc_lsb_mask;
			p = find_by_poc(d, h->lt_poc[i], true, lsb_mask);
			if (!p)
				continue;
			keep[p->slot] = true;
			p->long_term = true;
			if (h->lt_used_by_curr_pic[i]) {
				int e = add_entry(d, p);

				if (e >= 0 && d->sets.n_lt < HEVC_DPB_MAX_ENTRIES)
					d->sets.lt[d->sets.n_lt++] = (uint8_t)e;
			}
		}

		/* 没被 RPS 提到的，当场失去参考身份 */
		for (i = 0; i < (unsigned int)d->capacity; i++) {
			if (!keep[i] && (int)i != d->cur) {
				d->pics[i].is_ref = false;
				d->pics[i].long_term = false;
				reclaim(&d->pics[i]);
			}
		}
	}

	build_ref_list(d, h, 0);
	if (h->slice_type == HEVC_SLICE_B)
		build_ref_list(d, h, 1);

	/* 给当前帧找个空槽 */
	for (i = 0; i < (unsigned int)d->capacity; i++) {
		if (!d->pics[i].used) {
			slot = (int)i;
			break;
		}
	}
	if (slot < 0)
		return -1;

	{
		struct hevc_dpb_pic *p = &d->pics[slot];

		p->used = true;
		/* ×1000：引擎按 ns→timeval 拆，tv_usec 只有 µs 粒度，裸递增的
		 * 1..999 会全被截成 0，内核里 vb2_find_buffer 反查参考帧就全落空 */
		p->ts = d->ts_counter++ * 1000;
		p->poc = h->poc;
		p->is_ref = false;	/* end_frame 才定 */
		p->long_term = false;
		p->needed_for_output = false;
		p->on_screen = false;
		*ts_out = p->ts;
	}
	d->cur = slot;
	return slot;
}

void hevc_dpb_end_frame(struct hevc_dpb *d, const struct hevc_slice_hdr *h)
{
	struct hevc_dpb_pic *p;

	if (d->cur < 0)
		return;
	p = &d->pics[d->cur];

	/*
	 * IRAP + no_output_of_prior_pics：此前还没显示的图像直接丢弃，不再输出
	 * (C.5.2.2)。素材回绕/seek 到 IDR 时靠这个避免吐出上一段的尾巴。
	 */
	if (hevc_nal_is_irap(h->nal_unit_type) && h->no_output_of_prior_pics_flag) {
		int i;

		for (i = 0; i < d->capacity; i++) {
			if (i == d->cur)
				continue;
			d->pics[i].needed_for_output = false;
			reclaim(&d->pics[i]);
		}
	}

	/*
	 * 亚层非参考图(*_N)不会被后续帧引用。其余一律先当参考留着 —— 到底还
	 * 用不用，由下一帧的 RPS 说了算。
	 */
	switch (h->nal_unit_type) {
	case HEVC_NAL_TRAIL_N:
	case HEVC_NAL_TSA_N:
	case HEVC_NAL_STSA_N:
	case HEVC_NAL_RADL_N:
	case HEVC_NAL_RASL_N:
		p->is_ref = false;
		break;
	default:
		p->is_ref = true;
		break;
	}

	p->needed_for_output = h->pic_output_flag;
	if (!p->needed_for_output)
		reclaim(p);
	d->cur = -1;
}

void hevc_dpb_abort_frame(struct hevc_dpb *d)
{
	if (d->cur < 0)
		return;
	d->pics[d->cur].used = false;
	d->pics[d->cur].is_ref = false;
	d->pics[d->cur].needed_for_output = false;
	d->cur = -1;
}

int hevc_dpb_next_output(struct hevc_dpb *d, bool flush)
{
	int i, best = -1, pending = 0;

	for (i = 0; i < d->capacity; i++) {
		const struct hevc_dpb_pic *p = &d->pics[i];

		if (!p->used || !p->needed_for_output || i == d->cur)
			continue;
		pending++;
		if (best < 0 || p->poc < d->pics[best].poc)
			best = i;
	}
	if (best < 0)
		return -1;
	/* 攒够重排深度才开始吐，否则 B 帧会抢在参考帧前面上屏 */
	if (!flush && pending <= d->reorder_depth)
		return -1;
	return best;
}

void hevc_dpb_mark_displayed(struct hevc_dpb *d, int slot)
{
	if (slot < 0 || slot >= d->capacity)
		return;
	d->pics[slot].needed_for_output = false;
	reclaim(&d->pics[slot]);
}

void hevc_dpb_set_on_screen(struct hevc_dpb *d, int slot, bool on)
{
	if (slot < 0 || slot >= d->capacity)
		return;
	d->pics[slot].on_screen = on;
	if (!on)
		reclaim(&d->pics[slot]);
}
