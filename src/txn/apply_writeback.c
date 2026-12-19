/* SPDX-License-Identifier: AGPL-3.0-only */

#include "txn_apply_internal.h"
#include "txn_writer_internal.h"

void rr_apply_writeback_set_bytes(rr_apply_t *a, uint64_t bytes)
{
	a->store.writeback_bytes = bytes;
}

rr_status_t rr_apply_writeback_all(rr_apply_t *a)
{
	apply_store_t *s = &a->store;

	if (rr_apply_stopped(a)) {
		return RR_ERR_IO;
	}

	if (s->writer_count > 0) {
		return rr_apply_writer_post(s, APPLY_WRUN_WRITEBACK, 0);
	}

	rr_status_t st = RR_OK;
	size_t topics = s->topic_ops.definitions_only ? 0 : s->topic_count;

	for (size_t t = 0; t < topics; t++) {
		for (uint32_t p = 0; p < s->topics[t].part_count; p++) {
			st = rr_segment_writeback(s->topics[t].parts[p].seg);

			if (st != RR_OK) {
				return st;
			}
		}
	}

	return RR_OK;
}
