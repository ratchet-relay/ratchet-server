/* SPDX-License-Identifier: AGPL-3.0-only */

#include "ratchet/core/mem.h"
#include "storage_segment_internal.h"

#define FIRST_CAP 256u

void rr_segment_seqindex_push(rr_segment_t *seg, const rr_block_header_t *h, uint64_t pos)
{
	if (seg->index_lost || (seg->index_count > 0 && pos - seg->index[seg->index_count - 1].pos <
	                                                    RR_SEQINDEX_SPACING_BYTES)) {
		return;
	}

	if (seg->index_count == seg->index_cap) {
		size_t cap = seg->index_cap == 0 ? FIRST_CAP : seg->index_cap * 2;
		rr_seqindex_entry_t *p = rr_realloc(RR_MEM_INDEX, seg->index, cap * sizeof(*p));

		if (p == NULL) {
			rr_segment_seqindex_free(seg);
			seg->index_lost = true;
			return;
		}

		seg->index = p;
		seg->index_cap = cap;
	}

	rr_seqindex_entry_t *e = &seg->index[seg->index_count++];

	e->base_seq = h->base_seq;
	e->base_ts_us = h->base_ts_us;
	e->base_offset = h->base_offset;
	e->pos = pos;
}

void rr_segment_seqindex_free(rr_segment_t *seg)
{
	rr_free(seg->index);
	seg->index = NULL;
	seg->index_count = 0;
	seg->index_cap = 0;
}

rr_status_t rr_segment_seqindex_write(const rr_segment_t *seg, const char *idx_path)
{
	if (seg == NULL || idx_path == NULL) {
		return RR_ERR_INVALID;
	}

	if (seg->index_lost || seg->broken) {
		return RR_ERR_NOT_FOUND;
	}

	return rr_seqindex_write(idx_path, &seg->hdr, seg->index, seg->index_count, seg->write_pos);
}
