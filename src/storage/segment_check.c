/* SPDX-License-Identifier: AGPL-3.0-only */

#include "storage_segment_internal.h"

rr_status_t rr_segment_check_records(rr_block_scan_t *s, const rr_block_header_t *h,
                                     const uint8_t *rec, size_t len)
{
	size_t pos = 0;
	uint64_t last_seq = s->last_seq;
	uint64_t last_ts = s->last_ts;
	bool has_last = s->has_last;

	for (uint32_t i = 0; i < h->record_count; i++) {
		rr_record_t r;
		size_t used;

		if (rr_record_decode(rec + pos, len - pos, &r, &used) != RR_OK) {
			return RR_ERR_CORRUPT;
		}

		uint64_t seq = h->base_seq + r.seq_delta;
		uint64_t ts = h->base_ts_us + r.ts_delta_us;

		if (r.offset_delta != i || seq < h->base_seq || ts < h->base_ts_us) {
			return RR_ERR_CORRUPT;
		}

		if (has_last && (seq <= last_seq || ts < last_ts)) {
			return RR_ERR_CORRUPT;
		}

		last_seq = seq;
		last_ts = ts;
		has_last = true;
		pos += used;
	}

	if (pos != len) {
		return RR_ERR_CORRUPT;
	}

	s->last_seq = last_seq;
	s->last_ts = last_ts;
	s->has_last = has_last;
	return RR_OK;
}
